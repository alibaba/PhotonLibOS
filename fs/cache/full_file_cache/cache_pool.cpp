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

#include "cache_pool.h"
#include <cassert>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <vector>
#include <numeric>
#include <sys/statvfs.h>

#include "cache_store.h"
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/enumerable.h>
#include <photon/common/estring.h>
#include <photon/common/utility.h>
#include <photon/photon.h>
#include <photon/thread/thread11.h>
#include <photon/thread/workerpool.h>
#include <photon/fs/fiemap.h>
#include <photon/fs/path.h>

namespace photon {
namespace fs {

const uint64_t kGB = 1024 * 1024 * 1024;
const uint64_t kMaxFreeSpace = 50 * kGB;
const int64_t kEvictionMark = 5ll * kGB;
// Tightest of three overflow limits: calcWaterMark scales capacity by
// kWaterMarkRatio in uint64 before dividing, wrapping above 190,887,435 GB.
// 1 PiB keeps the water-mark arithmetic within range.
const uint64_t kMaxCapacityInGB = 1024 * 1024; // 1 PiB
const uint32_t kMaxScanWorkers = 64;

FileCachePool::FileCachePool(IFileSystem* mediaFs, uint64_t capacityInGB,
    uint64_t periodInUs, uint64_t diskAvailInBytes, uint64_t refillUnit,
    uint64_t storeCacheTTLUsecs, bool asyncInit, uint32_t initScanWorkers)
    : ICachePool(0, 128, -1U, false, storeCacheTTLUsecs),
      mediaFs_(mediaFs),
      capacityInGB_(capacityInGB),
      periodInUs_(periodInUs),
      diskAvailInBytes_(diskAvailInBytes),
      refillUnit_(refillUnit),
      totalUsed_(0),
      timer_(nullptr),
      running_(false),
      exit_(false),
      isFull_(false),
      asyncInit_(asyncInit) {
    initScanWorkers_ = std::min(initScanWorkers, kMaxScanWorkers);
    if (capacityInGB_ > kMaxCapacityInGB) {
        LOG_WARN("capacityInGB ` too large, clamped to ` to avoid water-mark overflow",
                 capacityInGB_, kMaxCapacityInGB);
        capacityInGB_ = kMaxCapacityInGB;
    }
    int64_t capacityInBytes = capacityInGB_ * kGB;
    waterMark_ = calcWaterMark(capacityInBytes, kMaxFreeSpace);
    // keep this relation : waterMark < riskMark < capacity
    riskMark_ = std::max(capacityInBytes - kEvictionMark,
                         (static_cast<int64_t>(waterMark_) + capacityInBytes) >> 1);
}

FileCachePool::~FileCachePool() {
  exit_ = true;
  if (timer_) {
    while (running_) {
      photon::thread_usleep(1);
    }
    delete timer_;
  }
  // Join the scan before freeing.
  if (scanJoin_) {
    photon::thread_interrupt(scanThread_, EINTR);
    photon::thread_join(scanJoin_);
    scanJoin_ = nullptr;
    scanThread_ = nullptr;
  }
  this->stores_clear();
  delete mediaFs_;
}

void FileCachePool::Init() {
  probeFiemap();
  timer_ = new photon::Timer(periodInUs_, {this, FileCachePool::timerHandler}, true, 8ULL * 1024 * 1024);
  // Scanning stat()s every cached file (seconds for a large cache).
  if (asyncInit_) {
    scanThread_ = photon::thread_create11(&FileCachePool::backgroundScan, this);
    scanJoin_ = photon::thread_enable_join(scanThread_);
  } else {
    traverseDir("/");
    scanDone_ = true;
  }
}

void FileCachePool::probeFiemap() {
  static const char* probePath = "/.photon_fiemap_probe";
  struct stat st = {};
  bool preExists = (mediaFs_->stat(probePath, &st) == 0);
  auto probe = mediaFs_->open(probePath, O_CREAT | O_RDWR, 0600);
  if (!probe) {
    LOG_ERRNO_RETURN(0, void(), "fiemap probe file open failed");
  }
  DEFER({
    delete probe;
    if (!preExists) mediaFs_->unlink(probePath);
  });

  char buf[4096] = {};
  if (probe->pwrite(buf, sizeof(buf), 0) != (ssize_t)sizeof(buf)) {
    LOG_INFO("fiemap probe write failed, errno `", ERRNO());
    return;
  }

  fiemap_t<1> fie(0, sizeof(buf));
  fie.fm_mapped_extents = 0;
  if (probe->fiemap(&fie) != 0 || fie.fm_mapped_extents == 0) {
    LOG_INFO("fiemap not supported on this filesystem, errno `", ERRNO());
    return;
  }

  // Overlayfs returns extents with FIEMAP_EXTENT_UNKNOWN, which are skipped
  // by queryRefillRange. Detect and fall back to in-memory range tracking.
  if (fie.fm_extents[0].fe_flags & FIEMAP_EXTENT_UNKNOWN) {
    LOG_INFO("fiemap returns UNKNOWN extents, falling back to range tracking");
    return;
  }

  fiemapSupported_ = true;
}

ICacheStore* FileCachePool::do_open(std::string_view pathname, int flags, mode_t mode) {
  SCOPED_LOCK(m_lock_);
  auto localFile = openMedia(pathname, flags, mode);
  if (!localFile) {
    return nullptr;
  }

  promoteToHot(pathname);

  auto find = fileIndex_.find(pathname);
  if (find == fileIndex_.end()) {
    struct stat st = {};
    uint64_t fileSize = 0;
    if (localFile->fstat(&st) == 0) {
      fileSize = st.st_blocks * kDiskBlockSize;
    }
    auto lruIter = lru_.push_front(fileIndex_.end());
    std::unique_ptr<LruEntry> entry(new LruEntry{lruIter, 1, fileSize});
    find = fileIndex_.emplace(pathname, std::move(entry)).first;
    lru_.front() = find;
    totalUsed_ += fileSize;
  } else {
    lru_.access(find->second->lruIter);
    find->second->openCount++;
  }

  demoteToCold();

  return new FileCacheStore(this, localFile, refillUnit_, find);
}

IFile* FileCachePool::openMedia(std::string_view name, int flags, int mode) {
   if (name.empty() || name[0] != '/') {
    LOG_ERROR_RETURN(EINVAL, nullptr, "pathname is invalid, path : `", name);
  }

  auto base_directory = Path(name.data()).dirname();
  auto ret = mkdir_recursive(base_directory, mediaFs_);
  if (ret) {
    LOG_ERRNO_RETURN(0, nullptr, "mkdir failed, path : `", name);
  }

  auto localFile = mediaFs_->open(name.data(), flags, mode);
  if (nullptr == localFile) {
    LOG_ERRNO_RETURN(0, nullptr,
        "cache store open failed, pathname : `, flags : `, mode : `", name, flags, mode);
  }
  return localFile;
}

int FileCachePool::set_quota(std::string_view pathname, size_t quota) {
  errno = ENOSYS;
  return -1;
}

int FileCachePool::stat(CacheStat* stat, std::string_view pathname) {
  errno = ENOSYS;
  return -1;
}

// Opens `name`, truncates it, then finalizes eviction.
// MUST be called WITHOUT m_lock_ held.
bool FileCachePool::evictOpenedFile(const std::string& name) {
  auto cacheStore = open(name, O_RDWR, 0644);
  const int openErr = cacheStore ? 0 : errno;
  DEFER(if (cacheStore) cacheStore->release());
  if (cacheStore && cacheStore->evict(0) != 0) {
    LOG_ERRNO_RETURN(0, false, "cache eviction failed, ", VALUE(name));
  }

  SCOPED_LOCK(m_lock_);
  auto it = fileIndex_.find(name);
  if (it == fileIndex_.end()) return true;
  if (cacheStore) {
    it->second->truncate_done = false;
  } else if (it->second->openCount != 0) {
    // Without a store we can only unlink a closed victim, not truncate a live one.
    LOG_ERROR_RETURN(openErr, false, "failed to open cache file for eviction, ", VALUE(name), ERRNO(openErr));
  }
  return afterFtrucate(it);
}

int FileCachePool::evict(std::string_view filename) {
  std::string name(filename);
  {
    SCOPED_LOCK(m_lock_);
    // Check cold tiers first
    for (auto* tier : coldTiers_) {
      if (tier->contains(filename)) {
        auto freed = evictColdVictim(tier, filename);
        return freed >= 0 ? 0 : -1;
      }
    }

    auto fileIter = fileIndex_.find(name);
    if (fileIter == fileIndex_.end()) {
      LOG_ERROR("Evict no such file , name: `", filename);
      return 0;
    }
    auto lruEntry = fileIter->second.get();
    if (lruEntry->openCount == 0) {
      lru_.mark_key_cleared(lruEntry->lruIter);
    }
  }
  return evictOpenedFile(name) ? 0 : -1;
}

int FileCachePool::evict(size_t size) {
  errno = ENOSYS;
  return -1;
}

int FileCachePool::rename(std::string_view oldname, std::string_view newname) {
  errno = ENOSYS;
  return -1;
}

bool FileCachePool::isFull() {
  return isFull_;
}

void FileCachePool::removeOpenFile(FileNameMap::iterator iter) {
  SCOPED_LOCK(m_lock_);
  iter->second->openCount--;
}

void FileCachePool::forceRecycle() {
  timerHandler(this);
}

void FileCachePool::updateLru(FileNameMap::iterator iter) {
  SCOPED_LOCK(m_lock_);
  lru_.access(iter->second->lruIter);
}

int64_t FileCachePool::updateSpace(FileNameMap::iterator iter, IFile* localFile,
                                   SpaceReservation* reservation) {
  SCOPED_LOCK(m_lock_);
  const auto reservedBytes = reservation ? reservation->bytes_ : 0;
  if (reservation) {
    assert(reservation->pool_ == this);
    reservation->releaseLocked();
  }
  // Serialize snapshots with accounting so an older observation cannot
  // overwrite one taken after a concurrent write or eviction.
  struct stat st = {};
  if (localFile->fstat(&st) != 0) {
    diskBudget_ = 0;
    LOG_ERRNO_RETURN(0, 0, "fstat failed updating cache usage, ", iter->first);
  }
  uint64_t size = kDiskBlockSize * st.st_blocks;
  auto lruEntry = iter->second.get();
  auto diff = static_cast<int64_t>(size) - static_cast<int64_t>(lruEntry->size);
  totalUsed_ += diff;
  lruEntry->size = size;
  if (diff > 0 && static_cast<uint64_t>(diff) > reservedBytes) diskBudget_ = 0;

  if (totalUsed_ >= riskMark_) {
    LOG_WARN("cache usage at risk mark, ", VALUE(totalUsed_), VALUE(riskMark_), VALUE(lruEntry->size));
    isFull_ = true;
  }
  return diff;
}

void FileCachePool::SpaceReservation::releaseLocked() {
  pool_->reserved_ -= bytes_;
  pool_ = nullptr;
}

FileCachePool::SpaceReservation::~SpaceReservation() {
  if (!pool_) return;
  SCOPED_LOCK(pool_->m_lock_);
  // A cancelled write may not have consumed any of the cached disk budget.
  if (bytes_) pool_->diskBudget_ = 0;
  releaseLocked();
}

int64_t FileCachePool::checkDiskBudgetLocked() {
  struct statvfs st = {};
  diskBudget_ = 0;
  if (mediaFs_->statvfs("/", &st) != 0) {
    if (!diskAvailInBytes_ && (errno == ENOSYS || errno == ENOTSUP)) return 0;
    LOG_ERRNO_RETURN(0, -1, "statvfs failed");
  }

  const auto avail = static_cast<uint64_t>(st.f_bavail) * st.f_frsize;
  const auto required = sat_add(reserved_, diskAvailInBytes_);
  diskBudget_ = avail > required ? avail - required : 0;
  // Bound stale headroom on shared media by bytes as well as by time.
  if (diskAvailInBytes_) {
    const auto step = std::max<uint64_t>(diskAvailInBytes_ / 8, refillUnit_);
    diskBudget_ = std::min(diskBudget_, step);
  }
  diskBudgetUpdatedUs_ = photon::now;
  return required > avail ? std::min<uint64_t>(required - avail, INT64_MAX) : 0;
}

FileCachePool::SpaceReservation FileCachePool::reserveSpace(size_t need) {
  if (!need) return SpaceReservation(this, 0);
  const auto capacity = capacityInGB_ * kGB;
  {
    SCOPED_LOCK(m_lock_);
    if (need > capacity - reserved_) {
      errno = ENOSPC;
      return {};
    }
    reserved_ += need;
    int64_t needEvictBytes = 0;
    if (diskBudget_ < need || photon::now - diskBudgetUpdatedUs_ >= kDiskCheckIntervalUs) {
      needEvictBytes = checkDiskBudgetLocked();
    } else {
      diskBudget_ -= need;
    }
    // Neither a failed probe nor a deficit larger than the entire cache
    // can be resolved by eviction.
    if (needEvictBytes < 0 || needEvictBytes > totalUsed_) {
      reserved_ -= need;
      LOG_ERROR_RETURN(ENOSPC, {}, "cannot reserve cache space, ", VALUE(need), VALUE(needEvictBytes));
    }
    if (needEvictBytes == 0 && totalUsed_ + reserved_ <= capacity)
      return SpaceReservation(this, need);
  }

  forceRecycle();
  SCOPED_LOCK(m_lock_);
  if (totalUsed_ + reserved_ > capacity || checkDiskBudgetLocked() != 0) {
    reserved_ -= need;
    LOG_ERROR_RETURN(ENOSPC, {}, "cannot reserve cache space after eviction, ", VALUE(need));
  }
  return SpaceReservation(this, need);
}

uint64_t FileCachePool::timerHandler(void* data) {
  auto cur = static_cast<FileCachePool*>(data);
  // Atomic test-and-set: only one vCPU runs eviction at a time.
  if (cur->running_.exchange(true)) {
    return 0;
  }
  DEFER(cur->running_ = false;);
  cur->eviction();
  return 0;
}

void FileCachePool::eviction() {
  uint64_t bytes = 0;
  DEFER({
    SCOPED_LOCK(m_lock_);
    if (bytes) diskBudget_ = 0;
    if (totalUsed_ < riskMark_) isFull_ = false;
  });
  int64_t actualEvict;
  {
    SCOPED_LOCK(m_lock_);
    const auto used = static_cast<uint64_t>(totalUsed_);
    const auto projected = used + reserved_;
    uint64_t needEvictBytes = std::max<int64_t>(0, checkDiskBudgetLocked());
    bytes = std::max(projected - std::min(projected, waterMark_), needEvictBytes);
    actualEvict = std::min(bytes, used);

    if (actualEvict <= 0) {
      return;
    }

    isFull_ = true;

    for (auto i = coldTiers_.size(); i > 0 && actualEvict > 0 && !exit_; --i) {
      auto* tier = coldTiers_[i - 1];
      while (actualEvict > 0 && !tier->empty() && !exit_) {
        auto freed = evictColdVictim(tier, tier->victim());
        if (freed >= 0) actualEvict -= freed;
      }
    }

    if (!lru_.empty() && !exit_) {
      LOG_AUDIT("eviction", VALUE(actualEvict), VALUE(bytes), VALUE(totalUsed_));
    }
  }

  uint64_t empty_files_sequence = 0;
  while (actualEvict > 0 && !exit_) {
    std::string fileName;
    uint64_t fileSize;
    {
      SCOPED_LOCK(m_lock_);
      if (lru_.empty() || totalUsed_ <= 0) break;
      auto fileIter = lru_.back();
      fileName = std::string(fileIter->first);
      auto lruEntry = fileIter->second.get();
      fileSize = lruEntry->size;
      if (lruEntry->openCount == 0) {
        lru_.mark_key_cleared(lruEntry->lruIter);
      } else {
        lru_.access(lruEntry->lruIter);
      }
      if (0 == fileSize) {
        if (0 == lruEntry->openCount) {
          afterFtrucate(fileIter);
        } else {
          empty_files_sequence++;
          if (empty_files_sequence >= lru_.size()) {
            LOG_ERROR("eviction: all ` LRU entries have size=0 with openCount>0, "
              "cannot make progress. actualEvict=`, totalUsed=`",
              lru_.size(), actualEvict, totalUsed_);
            break;
          }
        }
        continue;  // releases m_lock_ via SCOPED_LOCK scope
      }
      empty_files_sequence = 0;
    }
    // open()+evict()+finalize with m_lock_ released.
    evictOpenedFile(fileName);
    actualEvict -= fileSize;
    photon::thread_yield();
  }
}

uint64_t FileCachePool::calcWaterMark(uint64_t capacity, uint64_t maxFreeSpace) {
  return std::max(static_cast<uint64_t>(capacity * kWaterMarkRatio * 0.01),
    capacity > maxFreeSpace ? capacity - maxFreeSpace : 0);
}

// With m_lock_ held.
bool FileCachePool::afterFtrucate(FileNameMap::iterator iter) {
  auto lruEntry = iter->second.get();
  if (lruEntry->openCount == 0) {
    // No store can refill this file while we hold m_lock_.
    if (mediaFs_->unlink(iter->first.data()) != 0 && errno != ENOENT) {
      // mark_key_cleared() detached this victim. Keep charged files eligible for retry.
      if (lruEntry->size) {
        lru_.remove(lruEntry->lruIter);
        lruEntry->lruIter = lru_.push_front(iter);
      }
      LOG_ERRNO_RETURN(0, false, "failed to unlink cache file, ", iter->first);
    }
    totalUsed_ -= static_cast<int64_t>(lruEntry->size);
    lru_.remove(lruEntry->lruIter);
    fileIndex_.erase(iter);
  } else {
    // A refill can land after truncate(0). Serialize this snapshot with
    // updateSpace() so we never overwrite a newer write with a stale zero.
    struct stat st = {};
    if (mediaFs_->stat(iter->first.data(), &st) != 0) {
      LOG_ERRNO_RETURN(0, false, "stat failed after cache eviction, ", iter->first);
    }
    const auto size = st.st_blocks * kDiskBlockSize;
    totalUsed_ += static_cast<int64_t>(size) - static_cast<int64_t>(lruEntry->size);
    lruEntry->size = size;
  }
  if (totalUsed_ < 0) {
    totalUsed_ = 0;
  }
  return true;
}

int FileCachePool::traverseDir(const std::string& root) {
  if (initScanWorkers_ > 0) return traverseDirConcurrently(root);
  int count = 0;
  for (auto file : enumerable(Walker(mediaFs_, root))) {
    if (exit_) break;
    struct stat st = {};
    if (mediaFs_->stat(file.data(), &st) < 0) {
      LOG_ERROR("stat failed, name : `, errno `", file, ERRNO());
      continue;
    }
    insertFile(file, st.st_blocks * kDiskBlockSize);
    ++count;
    if (count % 1'000 == 0) photon::thread_yield();
  }
  LOG_INFO("` files under path `", count, root);
  return 0;
}

// Scans the sub-directories directly under root in parallel, one task per
// sub-tree. The tasks only collect the results; insertFile() is left to the
// calling coroutine, as it must be serialized under m_lock_.
int FileCachePool::traverseDirConcurrently(const std::string& root) {
  struct ScanEntry {
    std::string name;
    uint64_t size;
  };
  std::vector<std::string> subdirs;
  std::vector<std::vector<ScanEntry>> results;  // batches, guarded by lock
  size_t finished = 0;                          // sub-trees done, by lock too
  photon::mutex lock;
  photon::semaphore sem(0);
  int count = 0;

  // Runs on a worker thread: lists and stat()s one sub-tree into a batch.
  auto scanDir = [&](const std::string& dir) {
    std::vector<ScanEntry> entries;
    for (auto name : enumerable(Walker(mediaFs_, dir))) {
      if (exit_) break;
      struct stat st = {};
      if (mediaFs_->stat(name.data(), &st) < 0) {
        LOG_ERROR("stat failed, name : `, errno `", name, ERRNO());
        continue;
      }
      entries.push_back({std::string(name), st.st_blocks * kDiskBlockSize});
    }
    {
      SCOPED_LOCK(lock);
      results.push_back(std::move(entries));
      finished++;
    }
    sem.signal(1);
  };

  // insertFile()s the batches queued so far. Returns true once every sub-tree
  // is done (and its batch taken).
  auto insertResults = [&]() {
    std::vector<std::vector<ScanEntry>> taken;
    bool done;
    {
      SCOPED_LOCK(lock);
      done = finished == subdirs.size();
      taken.swap(results);
    }
    for (auto& entries : taken) {
      for (auto& e : entries) insertFile(e.name, e.size);
      count += entries.size();
      photon::thread_yield();
    }
    return done;
  };

  // Files directly under root, if any, are inserted right away.
  auto dirp = mediaFs_->opendir(root.c_str());
  if (!dirp) {
    LOG_ERRNO_RETURN(0, -1, "failed to opendir(`)", root);
  }
  DEFER(mediaFs_->closedir(dirp));

  std::string prefix = root;
  if (prefix.back() != '/') prefix.push_back('/');
  while (auto entry = dirp->readdir()) {
    if (exit_) break;
    std::string_view name = entry->d_name;
    if (is_dots(name)) continue;
    auto path = estring().appends(prefix, name);
    struct stat st = {};
    if (mediaFs_->lstat(path.c_str(), &st) < 0) {
      LOG_ERROR("lstat failed, name : `, errno `", path, ERRNO());
    } else if (S_ISDIR(st.st_mode)) {
      subdirs.push_back(path);
    } else if (mediaFs_->stat(path.c_str(), &st) == 0) {
      insertFile(path, st.st_blocks * kDiskBlockSize);
      count++;
    }
  }

  if (!subdirs.empty()) {
    photon::WorkPool wp(std::min<size_t>(initScanWorkers_, subdirs.size()),
                        photon::INIT_EVENT_NONE, photon::INIT_IO_NONE, -1);
    for (auto& dir : subdirs) {
      wp.async_call(new auto([&dir, &scanDir] { scanDir(dir); }));
    }
    while (!insertResults()) {
      if (exit_) break;
      sem.wait(1);
    }
  }

  LOG_INFO("` files under path `", count, root);
  return 0;
}

void FileCachePool::backgroundScan() {
  auto start = photon::now;
  traverseDir("/");
  scanDone_ = true;
  LOG_INFO("cache index scan finished, elapsed us: `", photon::now - start);
}

int FileCachePool::insertFile(std::string_view file, uint64_t fileSize) {
  SCOPED_LOCK(m_lock_);
  // Skip files already tracked.
  if (fileIndex_.find(file) != fileIndex_.end()) {
    return 0;
  }
  for (auto* tier : coldTiers_) {
    if (tier->contains(file)) return 0;
  }
  // Scanned files go to the idle tier directly.
  coldTiers_.back()->insert(file);
  totalUsed_ += fileSize;
  return 0;
}

void FileCachePool::adaptThresholds() {
  uint64_t count = std::accumulate(tierHits_.begin(), tierHits_.end(), 0ULL);
  for (size_t i = 0; i + 1 < tierHits_.size(); i++) {
    if (count > 0) {
      double ratio = static_cast<double>(tierHits_[i]) / count;
      // High ratio => this tier absorbs the bulk of hits, it has room to shrink.
      // Low ratio => hits leak to colder tiers, grow it.
      if (ratio > 0.90) thresholds_[i].adapt(0.80);
      else if (ratio < 0.50) thresholds_[i].adapt(1.25);
    }
    count -= tierHits_[i];
  }

  promoteCount_ = 0;
  tierHits_.fill(0);
}

// With m_lock_ held.
void FileCachePool::demoteToCold() {
  assert(m_lock_.locked());
  while (lru_.size() > thresholds_[0].value) {
    auto tailIt = lru_.back();
    if (tailIt->second->openCount != 0) break;

    coldTiers_[0]->insert(tailIt->first);
    lru_.remove(tailIt->second->lruIter);
    fileIndex_.erase(tailIt);
  }
  for (size_t i = 1; i < coldTiers_.size(); i++) {
    while (coldTiers_[i-1]->size() > thresholds_[i].value) {
      auto key = coldTiers_[i-1]->victim();
      coldTiers_[i]->insert(key);
      coldTiers_[i-1]->remove(key);
    }
  }
}

// With m_lock_ held.
void FileCachePool::promoteToHot(std::string_view filename) {
  assert(m_lock_.locked());
  auto find = fileIndex_.find(filename);
  if (find != fileIndex_.end()) {
    tierHits_[0]++;
    return;
  }

  bool found = false;
  for (size_t i = 0; i < coldTiers_.size(); ++i) {
    if (coldTiers_[i]->contains(filename)) {
      tierHits_[i + 1]++;
      found = true;
      coldTiers_[i]->remove(filename);
      break;
    }
  }
  if (!found) return;

  promoteCount_++;
  if (promoteCount_ >= kPromotesPerAdapt) adaptThresholds();

  struct stat st = {};
  uint64_t fileSize = 0;
  if (mediaFs_->stat(filename.data(), &st) == 0) {
    fileSize = st.st_blocks * kDiskBlockSize;
  }

  auto lruIter = lru_.push_front(fileIndex_.end());
  auto entry = std::unique_ptr<LruEntry>(new LruEntry{lruIter, 0, fileSize});
  auto iter = fileIndex_.emplace(filename, std::move(entry)).first;
  lru_.front() = iter;
}

// With m_lock_ held.
ssize_t FileCachePool::evictColdVictim(ColdCacheTier* tier, std::string_view name) {
  auto freed = truncateAndUnlink(name);
  tier->remove(name);
  if (freed >= 0) {
    totalUsed_ -= freed;
    if (totalUsed_ < 0) totalUsed_ = 0;
  }
  return freed;
}

// I/O only: does NOT touch totalUsed_ and does NOT require m_lock_.
ssize_t FileCachePool::truncateAndUnlink(std::string_view filename) {
  struct stat st = {};
  uint64_t fileSize = 0;
  if (mediaFs_->stat(filename.data(), &st) == 0) {
    fileSize = st.st_blocks * kDiskBlockSize;
  }

  if (fileSize > 0) {
    int err = mediaFs_->truncate(filename.data(), 0);
    if (err) {
      LOG_ERRNO_RETURN(0, -1, "truncate(0) failed, name : `", filename);
    }
  }
  int err = mediaFs_->unlink(filename.data());
  if (err) {
    // we still evict fileSize bytes even if unlink fails
    LOG_ERRNO_RETURN(0, fileSize, "unlink failed, name : `", filename);
  }
  return static_cast<ssize_t>(fileSize);
}

// --- InactiveCacheTier ---
bool InactiveCacheTier::contains(std::string_view name) {
  return index_.find(name) != index_.end();
}

void InactiveCacheTier::remove(std::string_view name) {
  auto it = index_.find(name);
  if (it == index_.end()) return;
  lru_.remove(it->second);
  index_.erase(it);
}

void InactiveCacheTier::insert(std::string_view name) {
  auto lruIt = lru_.push_front(index_.end());
  auto it = index_.emplace(name, lruIt).first;
  lru_.front() = it;
}

size_t InactiveCacheTier::size() { return index_.size(); }
bool InactiveCacheTier::empty() { return lru_.empty(); }
std::string_view InactiveCacheTier::victim() { return lru_.back()->first; }

// --- IdleCacheTier ---
bool IdleCacheTier::contains(std::string_view name) {
  return index_.find(name) != index_.end();
}

void IdleCacheTier::remove(std::string_view name) {
  auto it = index_.find(name);
  if (it == index_.end()) return;
  index_.erase(it);
}

void IdleCacheTier::insert(std::string_view name) {
  index_.emplace(name);
}

size_t IdleCacheTier::size() { return index_.size(); }
bool IdleCacheTier::empty() { return index_.empty(); }
std::string_view IdleCacheTier::victim() { return *index_.begin(); }

}
}
