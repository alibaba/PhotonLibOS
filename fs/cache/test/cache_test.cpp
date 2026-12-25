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


#include "../../../test/gtest.h"

#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cstring>
#include <cerrno>
#include <cstdio>
#include <algorithm>
#include <set>
#include <random>
#include <thread>
#include <vector>

#include <photon/common/utility.h>
#include <photon/photon.h>
#include <photon/common/alog.h>
#include <photon/fs/localfs.h>
#include <photon/fs/forwardfs.h>
#include <photon/fs/aligned-file.h>
#include <photon/thread/thread.h>
#include <photon/thread/std-compat.h>
#include <photon/common/io-alloc.h>
#include <photon/fs/cache/cache.h>

#include "../full_file_cache/cache_pool.h"
#include "../full_file_cache/cache_store.h"
#include "random_generator.h"

namespace photon {
namespace fs {


// Cleanup and recreate the test dir
inline void SetupTestDir(const std::string& dir) {
  std::string cmd = std::string("rm -r ") + dir;
  EXPECT_NE(-1, system(cmd.c_str()));
  cmd = std::string("mkdir -p ") + dir;
  EXPECT_NE(-1, system(cmd.c_str()));
}

// Returns true if /dev/shm has at least requiredBytes free; otherwise prints a
// skip notice and returns false. gtest 1.8 has no GTEST_SKIP, so callers must
// `return` on false.
inline bool RequireShmAvailable(size_t requiredBytes) {
  struct statvfs st;
  if (::statvfs("/dev/shm", &st) != 0) {
    fprintf(stderr, "  [ SKIPPED ] statvfs /dev/shm failed: %s\n",
            strerror(errno));
    return false;
  }
  size_t avail = static_cast<size_t>(st.f_bavail) * st.f_frsize;
  if (avail < requiredBytes) {
    size_t needMB = (requiredBytes + 1024 * 1024 - 1) / (1024 * 1024);
    size_t haveMB = avail / (1024 * 1024);
    fprintf(stderr,
            "  [ SKIPPED ] /dev/shm needs %zu MB free, only %zu MB available. "
            "Re-run container with --shm-size=%zum or larger.\n",
            needMB, haveMB, needMB + 64);
    return false;
  }
  return true;
}

// Returns true and emits a [ SKIPPED ] notice + releases the store if the
// host filesystem supports fiemap; the caller should `return` after a true
// result so the fallback-path tests stay deterministic on either backend.
inline bool SkipIfFiemapSupported(ICacheStore* store) {
  if (static_cast<FileCacheStore*>(store)->isFiemapUnavailable()) return false;
  fprintf(stderr,
          "  [ SKIPPED ] fiemap is supported on this filesystem; "
          "fallback range-map path cannot be exercised here.\n");
  store->release();
  return true;
}

void commonTest(bool cacheIsFull, bool enableDirControl, bool dirFull) {
  std::string prefix = "";
  const size_t dirQuota = 32ull * 1024 * 1024;
  const uint64_t refillSize = 1024 * 1024;
  if (enableDirControl) {
    prefix = "/John/bucket/";
  }

  std::string root("ease/cache/cache_test/");
  SetupTestDir(root);

  std::string subDir = prefix + "dir/dir/";
  SetupTestDir(root + subDir);
  EXPECT_NE(-1, std::system(std::string("touch " + root + subDir + "testFile").c_str()));

  struct stat st;
  auto ok = ::stat(std::string(root + subDir + "testFile").c_str(), &st);
  EXPECT_EQ(0, ok);

  std::string srcRoot("ease/cache/src_test/");
  SetupTestDir(srcRoot);
  auto srcFs = new_localfs_adaptor(srcRoot.c_str(), ioengine_psync);

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(srcFs, alignFs, refillSize,
      cacheIsFull ? 0 : 512, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, enableDirControl ? 2 : 0);
  auto cachePool = roCachedFs->get_pool();

  if (dirFull) {
    cachePool->set_quota(prefix, dirQuota);
  }
  SetupTestDir(srcRoot + prefix + "testDir");
  auto srcFile = srcFs->open(std::string(prefix + "/testDir/file_1").c_str(),
   O_RDWR|O_CREAT|O_TRUNC, 0644);

  UniformCharRandomGen gen(0, 255);
  off_t offset = 0;
  uint32_t kPageSize = 4 * 1024;
  uint32_t kFileSize = kPageSize * 16384; // 64MB
  uint32_t kPageCount = kFileSize / kPageSize;
  for (uint32_t i = 0; i < kPageCount; ++i) {
    std::vector<unsigned char> data;
    for (uint32_t j = 0; j < kPageSize; ++j) {
      data.push_back(gen.next());
    }
    srcFile->pwrite(data.data(), data.size(), offset);
    offset += kPageSize;
  }

  //  write some unaligned
  off_t lastOffset = offset;
  off_t unAlignedLen = 750;
  {
    std::vector<unsigned char> data;
    for (uint32_t j = 0; j < kPageSize; ++j) {
      data.push_back(gen.next());
    }
    srcFile->pwrite(data.data(), unAlignedLen, offset);
  }

  auto cachedFile = static_cast<ICachedFile*>(roCachedFs->open(
    std::string(prefix + "/testDir/file_1").c_str(), 0, 0644));

  //  test unaligned block
  {
    void* buf = malloc(kPageSize);
    auto ret = cachedFile->pread(buf, kPageSize, lastOffset);

    std::vector<unsigned char> src;
    src.reserve(kPageSize);
    auto retSrc = srcFile->pread(src.data(), kPageSize, lastOffset);

    EXPECT_EQ(0, std::memcmp(buf, src.data(), unAlignedLen));
    EXPECT_EQ(unAlignedLen, retSrc);
    EXPECT_EQ(unAlignedLen, ret);

    LOG_INFO("read again");

    // read again
    ret = cachedFile->pread(buf, kPageSize, lastOffset);
    EXPECT_EQ(unAlignedLen, ret);

    free(buf);
  }

  //  test aligned and unaligned block
  {
    void* buf = malloc(kPageSize * 4);
    auto ret = cachedFile->pread(buf, kPageSize * 4, lastOffset - 2 * kPageSize);

    std::vector<unsigned char> src;
    src.reserve(kPageSize * 4);
    auto retSrc = srcFile->pread(src.data(), kPageSize * 4, lastOffset - 2 * kPageSize);

    EXPECT_EQ(0, std::memcmp(buf, src.data(), 2 * kPageSize + unAlignedLen));
    EXPECT_EQ(2 * kPageSize + unAlignedLen, retSrc);
    EXPECT_EQ(2 * kPageSize + unAlignedLen, ret);

    LOG_INFO("read again");

    // read again
    ret = cachedFile->pread(buf, kPageSize * 4, lastOffset - 2 * kPageSize);
    EXPECT_EQ(2 * kPageSize + unAlignedLen, ret);

    free(buf);
  }

  std::vector<char> readBuf;
  readBuf.reserve(kPageSize);
  std::vector<char> readSrcBuf;
  readSrcBuf.reserve(kPageSize);
  for (int i = 0; i != 5; ++i) {
    EXPECT_EQ(kPageSize, cachedFile->read(readBuf.data(), kPageSize));
    srcFile->read(readSrcBuf.data(), kPageSize);
    EXPECT_EQ(0, std::memcmp(readBuf.data(), readSrcBuf.data(), kPageSize));
  }

  if (enableDirControl && !cacheIsFull) {
    CacheStat cstat = {};
    EXPECT_EQ(0, cachePool->stat(&cstat, std::string(prefix + "/testDir/file_1").c_str()));
    EXPECT_EQ(kFileSize / refillSize, cstat.total_size);
    cstat = {};
    EXPECT_EQ(0, cachedFile->get_store()->stat(&cstat));
    EXPECT_EQ(kFileSize / refillSize, cstat.total_size);
  }

  // test refill(3)
  if (!cacheIsFull) {
    auto inSrcFile = cachedFile->get_source();
    cachedFile->set_source(nullptr);
    struct stat stat;
    inSrcFile->fstat(&stat);
    cachedFile->ftruncate(stat.st_size);
    void* buf = malloc(kPageSize * 3);
    DEFER(free(buf));
    std::vector<char> src;
    src.reserve(kPageSize * 3);
    EXPECT_EQ(kPageSize, srcFile->pread(src.data(), kPageSize, 0));
    memcpy(buf, src.data(), kPageSize);

    EXPECT_EQ(kPageSize, cachedFile->refill(buf, kPageSize, 0));

    memset(buf, 0, kPageSize);
    EXPECT_EQ(kPageSize, cachedFile->pread(buf, kPageSize, 0));
    EXPECT_EQ(0, memcmp(buf, src.data(), kPageSize));

    struct stat st1;
    ::stat(std::string(root + prefix + "/testDir/file_1").c_str(), &st1);
    EXPECT_EQ(0, cachedFile->evict(0, kPageSize));
    struct stat st2;
    ::stat(std::string(root + prefix + "/testDir/file_1").c_str(), &st2);
#ifdef __linux__
    EXPECT_EQ(kPageSize, st1.st_blocks * 512 - st2.st_blocks * 512);
#endif

    // test refill last block
    src.clear();
    EXPECT_EQ(kPageSize + unAlignedLen, srcFile->pread(src.data(), kPageSize * 3, lastOffset - kPageSize));
    memcpy(buf, src.data(), kPageSize * 3);
    EXPECT_EQ(kPageSize + unAlignedLen, cachedFile->refill(buf, kPageSize * 3, lastOffset - kPageSize));
    memset(buf, 0, kPageSize * 3);
    EXPECT_EQ(kPageSize + unAlignedLen, cachedFile->pread(buf, kPageSize * 3, lastOffset - kPageSize));
    EXPECT_EQ(0, memcmp(buf, src.data(), kPageSize + unAlignedLen));

    cachedFile->set_source(inSrcFile);
  }

  //  test refill(2)
  if (!cacheIsFull) {
    auto inSrcFile = cachedFile->get_source();

    void* buf = malloc(kPageSize * 2);
    DEFER(free(buf));
    EXPECT_EQ(0, cachedFile->refill(kPageSize, 2 * kPageSize));

    cachedFile->set_source(nullptr);
    EXPECT_EQ(2 * kPageSize, cachedFile->pread(buf, 2 * kPageSize, kPageSize));
    std::vector<char> src;
    src.reserve(kPageSize * 2);
    EXPECT_EQ(kPageSize * 2, srcFile->pread(src.data(), 2 * kPageSize, kPageSize));
    EXPECT_EQ(0, memcmp(buf, src.data(), 2 * kPageSize));
    cachedFile->set_source(inSrcFile);

    // prefetch more than 16MB
    EXPECT_EQ(0, cachedFile->fadvise(234, 5000 * kPageSize, POSIX_FADV_WILLNEED));
    // prefetch tail
    EXPECT_EQ(0, cachedFile->fadvise(lastOffset - kPageSize, 5000 * kPageSize, POSIX_FADV_WILLNEED));
  }

  if (dirFull) {
    CacheStat cstat = {};
    EXPECT_EQ(0, cachePool->stat(&cstat, prefix));
    EXPECT_EQ(dirQuota / refillSize, cstat.total_size);
  }

  // test aligned section
  UniformInt32RandomGen genOffset(0, (kPageCount + 1) * kPageSize);
  UniformInt32RandomGen genSize(0, 8 * kPageSize);
  struct stat srcSt = {};
  srcFile->fstat(&srcSt);
  for (int i = 0; i != 10000; ++i) {
    auto tmpOffset = genOffset.next();
    auto size = genSize.next();

    if (tmpOffset >= srcSt.st_size) {
      size = 0;
    } else {
      size = tmpOffset + size > srcSt.st_size ? srcSt.st_size - tmpOffset : size;
    }
    void* buf = malloc(size);
    auto ret = cachedFile->pread(buf, size, tmpOffset);

    std::vector<unsigned char> src;
    src.reserve(size);
    auto retSrc = srcFile->pread(src.data(), size, tmpOffset);

    EXPECT_EQ(0, std::memcmp(buf, src.data(), size));
    EXPECT_EQ(size, retSrc);
    EXPECT_EQ(size, ret);
    free(buf);

    if (9900 == i && dirFull) {
      cachedFile->get_store()->set_quota(0);
    }
  }
  srcFile->close();

  photon::thread_usleep(1000 * 1000ull);
  ok = ::stat(std::string(root + subDir + "testFile").c_str(), &st);
  if (cacheIsFull && !dirFull) {
    // Zero capacity: the refilled file must stay empty on the media.
    struct stat dataSt = {};
    ASSERT_EQ(0, ::stat(std::string(root + prefix + "/testDir/file_1").c_str(), &dataSt));
    EXPECT_EQ(0, dataSt.st_blocks);
  } else {
    EXPECT_EQ(dirFull ? -1 : 0, ok);
  }

  if (enableDirControl) {
    auto ret = cachePool->evict(std::string(prefix + "/testDir").c_str());
    EXPECT_EQ(0, ret);
  }

  delete cachedFile;

  //  test smaller file
  {
    auto smallFile = srcFs->open(std::string(prefix + "/testDir/small").c_str(),
     O_RDWR|O_CREAT|O_TRUNC, 0644);
    DEFER(delete smallFile);
    int smallSize = 102;
    std::vector<char> smallData;
    for (int i = 0; i != smallSize; ++i) {
      smallData.push_back(gen.next());
    }
    EXPECT_EQ(smallSize, smallFile->pwrite(smallData.data(), smallData.size(), 0));

    auto smallCache = static_cast<ICachedFile*>(roCachedFs->open(
      std::string(prefix + "/testDir/small").c_str(), 0, 0644));
    DEFER(delete smallCache);

    void* sBuffer = malloc(kPageSize);
    DEFER(free(sBuffer));
    EXPECT_EQ(smallSize, smallCache->pread(sBuffer, kPageSize, 0));
    EXPECT_EQ(0, std::memcmp(sBuffer, smallData.data(), smallSize));

    memset(sBuffer, 0, kPageSize);
    EXPECT_EQ(smallSize, smallCache->pread(sBuffer, kPageSize, 0));
    EXPECT_EQ(0, std::memcmp(sBuffer, smallData.data(), smallSize));

    smallFile->close();
  }

  //  test refill
  {
    auto refillFile = srcFs->open(std::string(prefix + "/testDir/refill").c_str(),
     O_RDWR|O_CREAT|O_TRUNC, 0644);
    DEFER(delete refillFile);
    int refillSize = 4097;
    std::vector<char> refillData;
    for (int i = 0; i != refillSize; ++i) {
      refillData.push_back(gen.next());
    }
    EXPECT_EQ(refillSize, refillFile->pwrite(refillData.data(), refillData.size(), 0));

    auto refillCache = static_cast<ICachedFile*>(roCachedFs->open(
      std::string(prefix + "/testDir/refill").c_str(), 0, 0644));
    DEFER(delete refillCache);

    void* sBuffer = malloc(kPageSize * 2);
    DEFER(free(sBuffer));
    memset(sBuffer, 0, kPageSize * 2);
    EXPECT_EQ(kPageSize, refillCache->pread(sBuffer, kPageSize, 0));
    EXPECT_EQ(0, std::memcmp(sBuffer, refillData.data(), kPageSize));

    memset(sBuffer, 0, kPageSize * 2);
    EXPECT_EQ(refillSize, refillCache->pread(sBuffer, kPageSize * 2, 0));
    EXPECT_EQ(0, std::memcmp(sBuffer, refillData.data(), refillSize));

    refillFile->close();
  }

  delete srcFs;
  delete roCachedFs;
}

TEST(RoCachedFs, Basic) {
  commonTest(false, false, false);
}

TEST(RoCachedFs, BasicCacheFull) {
  commonTest(true, false, false);
}

// TEST(RoCachedFs, BasicWithDirControl) {
//   commonTest(false, true, false);
// }

// TEST(RoCachedFs, BasicCacheFullWithDirControl) {
//   commonTest(true, true, false);
// }

TEST(RoCachedFs, CacheWithOutSrcFile) {
  std::string root("ease/cache/cache_test_no_src/");
  SetupTestDir(root);

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      512, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  DEFER(delete roCachedFs);
  auto cachedFile = static_cast<ICachedFile*>(roCachedFs->open(
      std::string("/testDir/file_1").c_str(), 0, 0644));
  DEFER(delete cachedFile);

  cachedFile->ftruncate(1024 * 1024);
  std::vector<char> buf;
  int len = 8 * 1024;
  buf.reserve(len);
  EXPECT_EQ(len, cachedFile->pwrite(buf.data(), len, 4 * 1024));
  EXPECT_EQ(len / 2, cachedFile->pread(buf.data(), 4 * 1024, 4 * 1024));
  EXPECT_EQ(-1, cachedFile->pread(buf.data(), len, 0));

  auto writeFile = static_cast<ICachedFile*>(roCachedFs->open(
      std::string("/testDir/file_2").c_str(), 0, 0644));
  DEFER(delete writeFile);
  writeFile->ftruncate(1024 * 1024);
  buf.assign(len, 'a');
  EXPECT_EQ(len, writeFile->write(buf.data(), len));
  EXPECT_EQ(len, writeFile->write(buf.data(), len));
  std::vector<char> res;
  res.reserve(len);
  EXPECT_EQ(len, writeFile->pread(res.data(), len, 0));
  EXPECT_EQ(0, std::memcmp(buf.data(), res.data(), len));
  res.assign(len, '0');
  EXPECT_EQ(len, writeFile->pread(res.data(), len, len));
  EXPECT_EQ(0, std::memcmp(buf.data(), res.data(), len));
  EXPECT_EQ(-1, writeFile->pread(res.data(), len, len * 2));
}

TEST(RoCachedFS, xattr) {
  std::string root("ease/cache/cache_xattr/");
  SetupTestDir(root);
  std::string srcRoot("ease/cache/cache_xattr_src/");
  SetupTestDir(srcRoot);

  auto srcFs = new_localfs_adaptor(srcRoot.c_str());
  auto mediaFs = new_localfs_adaptor(root.c_str());
  auto roCachedFs = new_full_file_cached_fs(srcFs, mediaFs, 1024 * 1024, 512, 1000 * 1000 * 1,
                                            128ull * 1024 * 1024, nullptr, 0);
  DEFER(delete roCachedFs);

  std::string path = "/filexattr";
  auto xttarFile = srcFs->open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  DEFER(delete xttarFile);
  auto xattrFs = dynamic_cast<IFileSystemXAttr*>(roCachedFs);
  std::string name = "user.testxattr", value = "yes";
  char key[20], val[20];
  auto ret = xattrFs->setxattr(path.c_str(), name.c_str(), value.c_str(), value.size(), 0);
  EXPECT_EQ(0, ret);
  ret = xattrFs->listxattr(path.c_str(), key, 20);
  EXPECT_EQ(0, std::memcmp(key, name.data(), ret));
  ret = xattrFs->getxattr(path.c_str(), key, val, 20);
  EXPECT_EQ((ssize_t)value.size(), ret);
  EXPECT_EQ(0, std::memcmp(val, value.data(), ret));
  ret = xattrFs->removexattr(path.c_str(), key);
  EXPECT_EQ(0, ret);

  auto cachedFile = static_cast<ICachedFile*>(roCachedFs->open(path.c_str(), 0, 0644));
  DEFER(delete cachedFile);
  auto xattrfile = dynamic_cast<IFileXAttr*>(cachedFile);
  ret = xattrfile->fsetxattr(name.c_str(), value.c_str(), value.size(), 0);
  EXPECT_EQ(0, ret);
  ret = xattrfile->flistxattr(key, 20);
  EXPECT_EQ(0, std::memcmp(key, name.data(), ret));
  ret = xattrfile->fgetxattr(key, val, 20);
  EXPECT_EQ((ssize_t)value.size(), ret);
  EXPECT_EQ(0, std::memcmp(val, value.data(), ret));
  ret = xattrfile->fremovexattr(key);
  EXPECT_EQ(0, ret);
}

void* worker(void* arg) {
  auto fs = (ICachedFileSystem*)arg;
  char buffer[1024*1024];
  char buffersrc[1024*1024];
  std::vector<off_t> offset;
  for (auto i = 0; i < 2048; i++) {
    offset.push_back(i * 1024 * 1024);
  }
  auto fd = ::open("ease/cache/src_test/huge", O_RDONLY);
  DEFER(::close(fd));
  auto f = fs->open("/huge", O_RDONLY);
  DEFER(delete f);
  for (int i=0;i<4;i++) {
    shuffle(offset.begin(), offset.end());
    for (const auto &x : offset) {
      EXPECT_EQ((ssize_t)(1ULL<<20), ::pread(fd, buffersrc, 1024*1024, x));
      f->pread(buffer, 1024*1024, x);
      EXPECT_EQ(0, memcmp(buffer, buffersrc, 1024*1024));
      fs->get_pool()->evict();
      photon::thread_yield();
    }
  }
  return nullptr;
}

TEST(CachedFS, write_while_full) {
  std::string srcRoot("ease/cache/src_test/");
  SetupTestDir(srcRoot);
  EXPECT_NE(-1, system("dd if=/dev/urandom of=ease/cache/src_test/huge bs=1M count=2048"));

  std::string root("ease/cache/cache_test/");
  SetupTestDir(root);
  auto srcFs = new_localfs_adaptor(srcRoot.c_str());
  auto mediaFs = new_localfs_adaptor(root.c_str());
  auto roCachedFs = new_full_file_cached_fs(srcFs, mediaFs, 1024 * 1024, 1, 100 * 1000 * 1,
                                            128ull * 1024 * 1024, nullptr, 0);

  std::vector<photon::join_handle*> jhs;

  for (int i=0;i<2;i++) {
    jhs.emplace_back(photon::thread_enable_join(photon::thread_create(worker, roCachedFs)));
  }
  for (auto &x : jhs) {
    photon::thread_join(x);
  }
  delete roCachedFs;
  delete srcFs;
}

TEST(CachedFS, fn_trans_func) {
  std::string srcRoot("ease/cache/src_test/");
  SetupTestDir(srcRoot);
  EXPECT_NE(-1, system("mkdir ease/cache/src_test/path_aaa/"));
  EXPECT_NE(-1, system("mkdir ease/cache/src_test/path_bbb/"));
  EXPECT_NE(-1, system("dd if=/dev/urandom of=ease/cache/src_test/path_aaa/sha256:test bs=1K count=1"));
  EXPECT_NE(-1, system("cp ease/cache/src_test/path_aaa/sha256:test ease/cache/src_test/path_bbb/sha256:test"));

  std::string root("ease/cache/cache_test/");
  SetupTestDir(root);
  auto srcFs = new_localfs_adaptor(srcRoot.c_str());
  DEFER(delete srcFs);
  auto mediaFs = new_localfs_adaptor(root.c_str());
  struct NameTransCB {
    size_t fn_trans_sha256(std::string_view src, char *dest, size_t size) {
      auto p = src.find("/sha256:");
      if (p == std::string_view::npos) {
        return 0;
      }
      size_t len = src.size() - p;
      if (len > size) {
        LOG_WARN("filename length ` exceed `", len, size);
        return 0;
      }
      strcpy(dest, src.data() + p);
      return len;
    }
  }cb;
  auto cachedFs = new_full_file_cached_fs(srcFs, mediaFs, 1024 * 1024, 1, 100 * 1000 * 1,
                                          128ull * 1024 * 1024, nullptr, 0, {&cb, &NameTransCB::fn_trans_sha256});
  DEFER(delete cachedFs);
  char buf1[1024], buf2[1024];
  auto cachedFile1 = static_cast<ICachedFile*>(cachedFs->open("/path_aaa/sha256:test", 0, 0644));
  auto cachedFile2 = static_cast<ICachedFile*>(cachedFs->open("/path_bbb/sha256:test", 0, 0644));
  cachedFile1->read(buf1, 1024);
  auto cFile = mediaFs->open("/sha256:test", 0, 0644);
  DEFER(delete cFile);
  cFile->read(buf2, 1024);
  EXPECT_EQ(0, memcmp(buf1, buf2, 1024));
  auto cs1 = cachedFile1->get_store();
  auto cs2 = cachedFile2->get_store();
  EXPECT_EQ(cs1, cs2);
}

TEST(CachePool, evict_file) {
  std::string root = "ease/cache/evict_file_test/";
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  auto fileName = "/file_to_evict";
  auto cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, cacheStore);

  const size_t bufSize = 1024 * 1024;
  IOVector buffer(*cacheAllocator);
  buffer.push_back(bufSize);

  auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
  EXPECT_EQ(ret, (ssize_t)bufSize);

  ret = cacheStore->do_preadv2(buffer.iovec(), buffer.iovcnt(), 0, 0);
  EXPECT_EQ(ret, (ssize_t)bufSize);

  struct stat stBefore;
  std::string fullPath = root + fileName;
  EXPECT_EQ(0, ::stat(fullPath.c_str(), &stBefore));
  EXPECT_EQ(stBefore.st_size, (off_t)bufSize);

  EXPECT_EQ(0, cachePool->evict(fileName));

  ret = cacheStore->do_preadv2(buffer.iovec(), buffer.iovcnt(), 0, 0);
  EXPECT_EQ(ret, 0);

  struct stat stAfter;
  EXPECT_EQ(0, ::stat(fullPath.c_str(), &stAfter));
  EXPECT_EQ(stAfter.st_size, 0);

  cacheStore->release();

  cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, cacheStore);

  auto tres = cacheStore->try_preadv2(buffer.iovec(), buffer.iovcnt(), bufSize, 0);
  EXPECT_EQ(tres.refill_offset, (ssize_t)bufSize);
  EXPECT_EQ(tres.refill_size, bufSize);

  ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
  EXPECT_EQ(ret, (ssize_t)bufSize);

  ret = cacheStore->do_preadv2(buffer.iovec(), buffer.iovcnt(), 0, 0);
  EXPECT_EQ(ret, (ssize_t)bufSize);

  cacheStore->release();
}

TEST(CachePool, random_evict_file) {
  std::string root = "ease/cache/random_evict_file_test/";
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  const size_t bufSize = 1024 * 1024;
  IOVector buffer(*cacheAllocator);
  buffer.push_back(bufSize);
  auto fileName = "/huge_file";

  auto cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  cacheStore->set_actual_size(200 * bufSize);

  off_t last_evict_offset = 0;
  off_t written = 0;
  auto random_release_evict_open = [&]() {
    if (rand() % 5 == 0) {
      cacheStore->release();
      cacheStore = nullptr;
    }
    if (rand() % 3 == 0) {
      cachePool->evict(fileName);
      last_evict_offset = written;
    }
    if (rand() % 5 == 0 && cacheStore) {
      cacheStore->release();
      cacheStore = nullptr;
    }
    if (cacheStore == nullptr) {
      cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
    }
  };

  for (int i = 0; i < 100; i++) {
    random_release_evict_open();
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), written, 0);
    EXPECT_EQ(ret, (ssize_t)bufSize);
    written += ret;

    if (rand() % 4 == 0) {
      // write again
      random_release_evict_open();
      auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), written, 0);
      EXPECT_EQ(ret, (ssize_t)bufSize);
      written += ret;
    }

    for (int j = 0; j < 10; j++) {
      random_release_evict_open();
      off_t qoffset = (rand() % ((i + 1) * 3)) * bufSize;
      size_t qsize = (rand() % 10 + 1) * bufSize;
      auto qres = cacheStore->queryRefillRange(qoffset, qsize);
      if (qoffset + qsize <= (size_t)last_evict_offset || qoffset >= written ||
          (qoffset < last_evict_offset && qoffset + qsize > (size_t)written)) {
        EXPECT_EQ(qres.first, qoffset);
        EXPECT_EQ(qres.second, qsize);
      } else if (qoffset < last_evict_offset && qoffset + qsize <= (size_t)written) {
        EXPECT_EQ(qres.first, qoffset);
        EXPECT_EQ(qres.second, size_t(last_evict_offset - qoffset));
      } else if (qoffset >= last_evict_offset && qoffset + qsize > (size_t)written) {
        EXPECT_EQ(qres.first, written);
        EXPECT_EQ(qres.second, size_t(qoffset + qsize - written));
      } else {
        EXPECT_EQ(qres.second, 0ULL);
        IOVector read_buffer(*cacheAllocator);
        read_buffer.push_back(qsize);
        ret = cacheStore->do_preadv2(read_buffer.iovec(), read_buffer.iovcnt(), qoffset, 0);
        EXPECT_EQ(ret, (ssize_t)qsize);
      }
    }
  }

  if (cacheStore) cacheStore->release();
}

TEST(CachePool, open_same_file) {
  std::string root = "ease/cache/open_same_file/";
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  auto fileName = "/testDir/testfile";

  uint64_t written = 0;
  for (int j = 0; j < 5; j++) {
    std::vector<ICacheStore*> cacheStores;
    for (int i = 0; i < 10; i++) {
      cacheStores.push_back(cachePool->open(fileName, O_CREAT | O_RDWR, 0644));
      ASSERT_NE(nullptr, cacheStores.back());
    }

    const size_t bufSize = 1024 * 1024;
    IOVector buffer(*cacheAllocator);
    buffer.push_back(bufSize);

    for (auto cacheStore : cacheStores) {
      if (rand() % 2 == 0) {
        cacheStore->release();
      } else {
        auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), written, 0);
        EXPECT_EQ(ret, (ssize_t)bufSize);
        written += ret;
        cacheStore->release();
      }
    }
  }
}

// Friend accessor — declared as friend in FileCachePool.
struct FileCachePoolTest {
  static void set_demote_threshold(FileCachePool *p, uint32_t limit) {
    p->thresholds_[0].min = limit;
    p->thresholds_[0].value = limit;
  }
  static void set_inactive_demote_threshold(FileCachePool *p, uint32_t limit) {
    p->thresholds_[1].min = limit;
    p->thresholds_[1].value = limit;
  }
  static size_t active_size(FileCachePool *p) { return p->lru_.size(); }
  static size_t inactive_size(FileCachePool *p) { return p->inactiveTier_.size(); }
  static size_t idle_size(FileCachePool *p) { return p->idleTier_.size(); }
  static int64_t total_used(FileCachePool *p) { return p->totalUsed_; }
  static bool active(FileCachePool *p, std::string_view n) {
    return p->fileIndex_.find(n) != p->fileIndex_.end();
  }
  static bool inactive(FileCachePool *p, std::string_view n) {
    return p->inactiveTier_.contains(n);
  }
  static bool idle(FileCachePool *p, std::string_view n) {
    return p->idleTier_.contains(n);
  }
  static bool scan_done(FileCachePool *p) { return p->scanDone_.load(); }
  static uint64_t reserved(FileCachePool *p) { return p->reserved_; }
  static photon::mutex& pool_lock(FileCachePool* p) { return p->m_lock_; }
  static bool all_files_closed(FileCachePool* p) {
    SCOPED_LOCK(p->m_lock_);
    for (auto& it : p->fileIndex_) {
      if (it.second->openCount != 0) return false;
    }
    return true;
  }
  static uint64_t water_mark(FileCachePool *p) { return p->waterMark_; }
  static int64_t risk_mark(FileCachePool *p) { return p->riskMark_; }
  static uint64_t capacity_in_gb(FileCachePool *p) { return p->capacityInGB_; }
};

// Poll until the background index scan finishes (or timeout). Returns true on
// completion.
static bool WaitScanDone(FileCachePool *pool, uint64_t timeoutUs = 30'000'000) {
  uint64_t waited = 0;
  while (!FileCachePoolTest::scan_done(pool) && waited < timeoutUs) {
    photon::thread_usleep(1000);
    waited += 1000;
  }
  return FileCachePoolTest::scan_done(pool);
}

// Open through the pool then immediately release.
static bool openClose(ICachePool* pool, const char* name) {
  auto s = pool->open(name, O_CREAT | O_RDWR, 0644);
  bool success = (s != nullptr);
  if (s) s->release();
  return success;
}

struct CacheStoreTest : ICacheStore {
  static uint32_t refs(ICacheStore* store) {
    return (store->*&CacheStoreTest::ref_).load();
  }
  static bool detached(ICacheStore* store) {
    return store->*&CacheStoreTest::detached_;
  }
  static void mark_need_detach(ICacheStore* store) {
    store->*&CacheStoreTest::need_detach_ = true;
  }
};

TEST(CachePool, release_normal_multi_handle) {
  std::string root = "ease/cache/release_normal_multi_handle/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cachedFs = new_full_file_cached_fs(nullptr, alignFs, 4 * 1024, 1,
      1000 * 1000, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr,
      60'000'000);
  ASSERT_NE(nullptr, cachedFs);
  DEFER(delete cachedFs);
  auto pool = cachedFs->get_pool();

  constexpr int kHandles = 8;
  std::vector<ICacheStore*> handles;
  DEFER(for (auto handle : handles) if (handle) handle->release());
  for (int i = 0; i < kHandles; ++i) {
    handles.push_back(pool->open("/file", O_CREAT | O_RDWR | O_CACHE_ONLY, 0644));
    ASSERT_NE(nullptr, handles.back());
    ASSERT_EQ(handles.front(), handles.back());
  }
  auto store = handles.front();
  EXPECT_EQ(kHandles, CacheStoreTest::refs(store));
  std::vector<photon::join_handle*> threads;
  for (int i = 0; i < kHandles; ++i) {
    threads.push_back(photon::thread_enable_join(photon::thread_create11([&, i] {
      photon::thread_usleep((i % 4) * 200);
      handles[i]->release();
      handles[i] = nullptr;
    })));
  }
  for (auto thread : threads) photon::thread_join(thread);

  auto reopened = pool->open("/file", O_CREAT | O_RDWR | O_CACHE_ONLY, 0644);
  ASSERT_NE(nullptr, reopened);
  DEFER(reopened->release());
  EXPECT_EQ(store, reopened);
  EXPECT_EQ(1u, CacheStoreTest::refs(reopened));
  EXPECT_FALSE(CacheStoreTest::detached(reopened));
}

TEST(CachePool, release_detach_single_handle) {
  std::string root = "ease/cache/release_detach_single_handle/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cachedFs = new_full_file_cached_fs(nullptr, alignFs, 4 * 1024, 1,
      1000 * 1000, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr,
      60'000'000);
  ASSERT_NE(nullptr, cachedFs);
  DEFER(delete cachedFs);
  auto pool = cachedFs->get_pool();
  auto filePool = dynamic_cast<FileCachePool*>(pool);
  ASSERT_NE(nullptr, filePool);

  auto store = pool->open("/file", O_CREAT | O_RDWR | O_CACHE_ONLY, 0644);
  ASSERT_NE(nullptr, store);
  DEFER(if (store) store->release());
  char data[4 * 1024];
  memset(data, 'd', sizeof(data));
  struct iovec write_iov{data, sizeof(data)};
  ASSERT_EQ(static_cast<ssize_t>(sizeof(data)), store->pwritev2(&write_iov, 1, 0, 0));
  EXPECT_EQ(1u, CacheStoreTest::refs(store));
  store->release(true);
  store = nullptr;
  EXPECT_TRUE(FileCachePoolTest::all_files_closed(filePool));

  auto reopened = pool->open("/file", O_CREAT | O_RDWR | O_CACHE_ONLY, 0644);
  ASSERT_NE(nullptr, reopened);
  DEFER(reopened->release());
  EXPECT_FALSE(CacheStoreTest::detached(reopened));
  EXPECT_EQ(1u, CacheStoreTest::refs(reopened));
  char buf[sizeof(data)];
  struct iovec read_iov{buf, sizeof(buf)};
  ASSERT_EQ(static_cast<ssize_t>(sizeof(buf)), reopened->preadv2(&read_iov, 1, 0, 0));
  EXPECT_EQ(0, memcmp(buf, data, sizeof(buf)));
}

TEST(CachePool, release_need_detach_multi_handle_concurrent) {
  std::string root = "ease/cache/release_need_detach_multi_handle/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cachedFs = new_full_file_cached_fs(nullptr, alignFs, 4 * 1024, 1,
      1000 * 1000, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr,
      60'000'000);
  ASSERT_NE(nullptr, cachedFs);
  DEFER(delete cachedFs);
  auto pool = cachedFs->get_pool();
  auto filePool = dynamic_cast<FileCachePool*>(pool);
  ASSERT_NE(nullptr, filePool);

  std::atomic<photon::vcpu_base*> vcpu{nullptr};
  std::atomic<int> init_result{1};
  std::atomic<bool> stop{false};
  std::thread worker([&] {
    int ret = photon::init(photon::INIT_EVENT_EPOLL, photon::INIT_IO_NONE);
    if (ret != 0) {
      init_result = ret;
      return;
    }
    vcpu = photon::get_vcpu();
    init_result = 0;
    while (!stop) photon::thread_usleep(1000);
    photon::fini();
  });
  DEFER({ stop = true; worker.join(); });
  while (init_result == 1) photon::thread_usleep(100);
  ASSERT_EQ(0, init_result.load());

  constexpr int kHandles = 8;
  std::vector<ICacheStore*> handles;
  DEFER(for (auto handle : handles) if (handle) handle->release());
  for (int i = 0; i < kHandles; ++i) {
    handles.push_back(pool->open("/file", O_CREAT | O_RDWR | O_CACHE_ONLY, 0644));
    ASSERT_NE(nullptr, handles.back());
    ASSERT_EQ(handles.front(), handles.back());
  }
  EXPECT_EQ(kHandles, CacheStoreTest::refs(handles.front()));
  char data[4 * 1024];
  memset(data, 'm', sizeof(data));
  struct iovec write_iov{data, sizeof(data)};
  ASSERT_EQ(static_cast<ssize_t>(sizeof(data)),
            handles.front()->pwritev2(&write_iov, 1, 0, 0));
  CacheStoreTest::mark_need_detach(handles.front());

  std::atomic<bool> start{false};
  std::vector<photon::join_handle*> threads;
  for (int i = 0; i < kHandles; ++i) {
    auto thread = photon::thread_create11([&, i] {
      while (!start) photon::thread_yield();
      photon::thread_usleep((i % 4) * 200);
      handles[i]->release();
      handles[i] = nullptr;
    });
    threads.push_back(photon::thread_enable_join(thread));
    if (i & 1) {
      EXPECT_EQ(0, photon::thread_migrate(thread, vcpu.load()));
    }
  }
  start = true;
  for (auto thread : threads) photon::thread_join(thread);
  EXPECT_TRUE(FileCachePoolTest::all_files_closed(filePool));

  auto reopened = pool->open("/file", O_CREAT | O_RDWR | O_CACHE_ONLY, 0644);
  ASSERT_NE(nullptr, reopened);
  DEFER(reopened->release());
  EXPECT_FALSE(CacheStoreTest::detached(reopened));
  EXPECT_EQ(1u, CacheStoreTest::refs(reopened));
  char buf[sizeof(data)];
  struct iovec read_iov{buf, sizeof(buf)};
  ASSERT_EQ(static_cast<ssize_t>(sizeof(buf)), reopened->preadv2(&read_iov, 1, 0, 0));
  EXPECT_EQ(0, memcmp(buf, data, sizeof(buf)));
}

TEST(CachePool, detach_release_concurrent_read) {
  std::string root = "ease/cache/release_detach_reader/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 4 * 1024, 1,
      1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000);
  DEFER(delete roCachedFs);
  auto pool = roCachedFs->get_pool();
  auto filePool = dynamic_cast<FileCachePool*>(pool);
  ASSERT_NE(nullptr, filePool);

  ASSERT_EQ(0, photon_std::work_pool_init(1, photon::INIT_EVENT_DEFAULT,
                                          photon::INIT_IO_NONE));
  std::atomic<bool> done{false};
  std::atomic<bool> setup_failed{false};
  photon_std::thread scenario([&] {
    auto trap = pool->open("/trap", O_CREAT | O_RDWR, 0644);
    auto doomed = pool->open("/doomed", O_CREAT | O_RDWR, 0644);
    auto s = pool->open("/victim", O_CREAT | O_RDWR, 0644);
    if (!trap || !doomed || !s) {
      setup_failed = true;
      done = true;
      return;
    }

    std::atomic<bool> readerReady{false};
    std::atomic<bool> readerDone{false};
    std::atomic<bool> stop{false};
    auto reader = photon::thread_create11([&] {
      auto s2 = pool->open("/victim", O_RDONLY, 0);
      if (!s2) {
        setup_failed = true;
        readerReady = true;
        readerDone = true;
        return;
      }
      readerReady = true;
      char buf[4 * 1024];
      while (!stop) {
        // Empty-file reads reach tryget_size() and its store lock.
        struct iovec iov{buf, sizeof(buf)};
        s2->preadv2(&iov, 1, 0, 0);
        photon::thread_yield();
      }
      s2->release();
      readerDone = true;
    });
    (void)reader;
    while (!readerReady) photon::thread_yield();
    if (setup_failed) {
      done = true;
      return;
    }

    trap->release();

    std::atomic<bool> holding{false};
    auto holder = photon::thread_create11([&] {
      SCOPED_LOCK(FileCachePoolTest::pool_lock(filePool));
      holding = true;
      photon::thread_usleep(500 * 1000);
    });
    (void)holder;
    while (!holding) photon::thread_yield();

    // Expire one entry through the timer and another through release(true).
    photon::thread_usleep(5 * 1000);
    doomed->release();
    photon::thread_usleep(5 * 1000);

    s->release(true);
    stop = true;

    while (!readerDone) photon::thread_usleep(1000);
    done = true;
  });

  uint64_t waited = 0;
  while (!done && waited < 10'000'000) {
    photon::thread_usleep(10 * 1000);
    waited += 10 * 1000;
  }
  // A deadlocked worker cannot be joined, so the watchdog failure is process-fatal.
  ASSERT_TRUE(done) << "release(true) blocked against a same-vCPU reader";
  scenario.join();
  EXPECT_FALSE(setup_failed) << "failed to open a test store";
  photon_std::work_pool_fini();
}

TEST(CachePool, concurrent_open_release_stress) {
  const int kVcpus = 4;
  const int kThreads = 16;
  const int kIters = 10'000;
  const int kNameCount = 8;

  std::string root = "ease/cache/concurrent_open_release/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 4 * 1024, 1,
      1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr,
      10'000'000);
  DEFER(delete roCachedFs);
  auto pool = roCachedFs->get_pool();
  auto filePool = dynamic_cast<FileCachePool*>(pool);
  ASSERT_NE(nullptr, filePool);

  ASSERT_EQ(0, photon_std::work_pool_init(kVcpus, photon::INIT_EVENT_DEFAULT,
                                          photon::INIT_IO_NONE));
  DEFER(photon_std::work_pool_fini());

  std::atomic<int> open_failures{0};
  std::atomic<int> io_failures{0};
  auto worker = [&](int tid) {
    std::mt19937 rng(0x9e3779b9u ^ static_cast<uint32_t>(tid));
    char write_buf[4 * 1024];
    char read_buf[4 * 1024];
    memset(write_buf, tid, sizeof(write_buf));
    for (int it = 0; it < kIters; ++it) {
      std::string name = "/f_" + std::to_string(rng() % kNameCount);
      auto store = pool->open(name, O_CREAT | O_RDWR | O_CACHE_ONLY, 0644);
      if (!store) {
        open_failures.fetch_add(1);
        continue;
      }

      off_t offset = (static_cast<off_t>(tid) * kIters + it) * sizeof(write_buf);
      struct iovec write_iov{write_buf, sizeof(write_buf)};
      auto write_ret = store->pwritev2(&write_iov, 1, offset, 0);
      struct iovec read_iov{read_buf, sizeof(read_buf)};
      ssize_t read_ret = -1;
      if (write_ret == static_cast<ssize_t>(sizeof(write_buf))) {
        read_ret = store->preadv2(&read_iov, 1, offset, 0);
      }
      if (read_ret != static_cast<ssize_t>(sizeof(read_buf)) ||
          memcmp(write_buf, read_buf, sizeof(write_buf)) != 0) {
        io_failures.fetch_add(1);
      }

      if ((tid + it) % 16 == 0) {
        // Detach while another handle keeps the old store alive.
        auto old_handle = pool->open(name, O_CREAT | O_RDWR | O_CACHE_ONLY, 0644);
        if (!old_handle) {
          open_failures.fetch_add(1);
          store->release();
          continue;
        }
        store->release(true);
        old_handle->release();
      } else {
        store->release();
      }
    }
  };

  std::vector<photon_std::thread> threads;
  for (int i = 0; i < kThreads; ++i) threads.emplace_back(worker, i);
  for (auto& t : threads) t.join();

  EXPECT_EQ(0, open_failures.load());
  EXPECT_EQ(0, io_failures.load());
  for (int i = 0; i < kNameCount; ++i) {
    std::string name = "/f_" + std::to_string(i);
    EXPECT_TRUE(openClose(pool, name.c_str()));
  }

  pool->stores_clear();
  EXPECT_TRUE(FileCachePoolTest::all_files_closed(filePool));
}

// `capacityInGB * kGB` used to overflow and wreck all three water marks
// (negative riskMark_ -> instant ENOSPC on writes; huge waterMark_ -> eviction
// wipes everything). The constructor now clamps the upper bound.
TEST(CachePool, huge_capacity_does_not_overflow_water_marks) {
  std::string root = "ease/cache/huge_capacity_test/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);
  using T = FileCachePoolTest;

  auto makePool = [&](uint64_t capacityInGB) {
    auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
    auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
    return new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024, capacityInGB,
        1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  };

  for (uint64_t capacityInGB : {uint64_t(1) << 33, uint64_t(1) << 34,
                                UINT64_MAX}) {
    auto roCachedFs = makePool(capacityInGB);
    DEFER(delete roCachedFs);
    auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
    ASSERT_NE(nullptr, pool);

    auto capacity = static_cast<int64_t>(T::capacity_in_gb(pool) * 1024 * 1024 * 1024);
    // keep this relation : waterMark < riskMark < capacity
    EXPECT_GT((int64_t)T::water_mark(pool), 0) << "capacityInGB=" << capacityInGB;
    EXPECT_LT((int64_t)T::water_mark(pool), T::risk_mark(pool))
        << "capacityInGB=" << capacityInGB;
    EXPECT_LT(T::risk_mark(pool), capacity) << "capacityInGB=" << capacityInGB;

    // Original symptom: the wrecked marks latch isFull_ after the first
    // updateSpace(), so every later write gets ENOSPC.
    auto f = roCachedFs->open("/write_probe", O_CREAT | O_RDWR, 0644);
    ASSERT_NE(nullptr, f);
    DEFER(delete f);
    ASSERT_EQ(0, f->ftruncate(4 * 1024 * 1024));
    std::vector<char> buf(1024 * 1024);
    for (int i = 0; i < 4; i++) {
      EXPECT_EQ((ssize_t)buf.size(),
                f->pwrite(buf.data(), buf.size(), i * (off_t)buf.size()))
          << "write #" << i << ", capacityInGB=" << capacityInGB;
    }
  }

  // capacityInGB == 0 means "zero capacity, never cache": all marks are 0, so the
  // first updateSpace() latches isFull_. RoCachedFs.BasicCacheFull depends on it,
  // so the clamp must leave 0 alone.
  auto roCachedFs = makePool(0);
  DEFER(delete roCachedFs);
  auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
  ASSERT_NE(nullptr, pool);
  EXPECT_EQ(0u, T::capacity_in_gb(pool));
  EXPECT_EQ(0u, T::water_mark(pool));
  EXPECT_EQ(0, T::risk_mark(pool));
}

// Writes one 1 MiB file through the pool and waits for its store to expire so
// the file becomes evictable.
static ssize_t writeCachedMiB(ICachePool* pool, IOAlloc* alloc, const std::string& name) {
  ssize_t ret;
  int err;
  {
    auto store = pool->open(name, O_CREAT | O_RDWR, 0644);
    if (!store) return -1;
    DEFER(store->release());
    IOVector buffer(*alloc);
    buffer.push_back(1024 * 1024);
    ret = store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    err = errno;
  }
  photon::thread_usleep(20 * 1000);  // store TTL is 1ms in these pools
  errno = err;  // errno does not survive a coroutine switch
  return ret;
}

static uint64_t fsAvail(const char* path) {
  struct statvfs st = {};
  if (::statvfs(path, &st) != 0) return 0;
  return static_cast<uint64_t>(st.f_bavail) * st.f_frsize;
}

TEST(CachePool, reservation_counts_towards_capacity) {
  constexpr uint64_t kMiB = 1ull << 20;
  constexpr uint64_t kCapacity = 1ull << 30;
  const std::string root = "ease/cache/reserve_counts/";
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4096, true, true);
  AlignedAlloc alloc(4096);
  auto fs = new_full_file_cached_fs(nullptr, alignFs, kMiB, 1,
      100 * 1000 * 1000, 0, &alloc, 0, nullptr, 1000);
  ASSERT_NE(nullptr, fs);
  DEFER(delete fs);
  auto pool = static_cast<FileCachePool*>(fs->get_pool());
  using T = FileCachePoolTest;

  ASSERT_EQ((ssize_t)kMiB, writeCachedMiB(pool, &alloc, "/a"));
  const auto used = T::total_used(pool);
  EXPECT_FALSE(pool->reserveSpace(kCapacity + kMiB).held());
  EXPECT_EQ(ENOSPC, errno);
  EXPECT_EQ(used, T::total_used(pool));
  EXPECT_EQ(0u, T::reserved(pool));

  {
    // Leave less than one refill free, but allow /a and /b to have
    // different metadata overhead in st_blocks.
    ASSERT_GT(used, 0);
    const auto reserved = kCapacity - used - kMiB / 2;
    auto inFlight = pool->reserveSpace(reserved);
    ASSERT_TRUE(inFlight.held());
    ASSERT_EQ((ssize_t)kMiB, writeCachedMiB(pool, &alloc, "/b"));
    struct stat st = {};
    ASSERT_EQ(0, mediaFs->stat("/a", &st));
    EXPECT_EQ(0, st.st_blocks);
    ASSERT_EQ(0, mediaFs->stat("/b", &st));
    EXPECT_EQ(st.st_blocks * FileCachePool::kDiskBlockSize, T::total_used(pool));
    EXPECT_EQ(reserved, T::reserved(pool));
    EXPECT_LE(T::total_used(pool) + T::reserved(pool), kCapacity);
  }
  EXPECT_EQ(0u, T::reserved(pool));
}

TEST(CachePool, evict_reconciles_concurrent_refill) {
  // A detached store can still write the same file under a different range
  // lock. Complete its write after truncate(0), before eviction accounts it.
  struct File : ForwardFile_Ownership {
    ICacheStore* writer;
    File(IFile* file, ICacheStore* writer) : ForwardFile_Ownership(file, true), writer(writer) {}
    int ftruncate(off_t length) override {
      int ret = m_file->ftruncate(length);
      if (!ret && !length && writer) {
        char page[4096] = {};
        EXPECT_EQ(sizeof(page), writer->pwrite(page, sizeof(page), 0));
        writer = nullptr;
      }
      return ret;
    }
  };
  struct Media : ForwardFS_Ownership {
    ICacheStore* writer = nullptr;
    explicit Media(IFileSystem* fs) : ForwardFS_Ownership(fs, true) {}
    IFile* open(const char* path, int flags, mode_t mode) override {
      auto file = m_fs->open(path, flags, mode);
      return file && writer ? new File(file, writer) : file;
    }
  };
  const std::string root = "ease/cache/evict_refill/";
  SetupTestDir(root);
  auto media = new Media(new_localfs_adaptor(root.c_str(), ioengine_psync));
  FileCachePool pool(media, 1, 100'000'000, 0, 4096);
  pool.Init();
  auto writer = pool.open("/data", O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, writer);
  DEFER(writer->release());
  char data[8192] = {};
  ASSERT_EQ(sizeof(data), writer->pwrite(data, sizeof(data), 0));
  auto handle = pool.open("/data", O_RDWR, 0644);
  ASSERT_EQ(writer, handle);
  handle->release(true);
  media->writer = writer;
  ASSERT_EQ(0, pool.evict("/data"));
  struct stat st = {};
  ASSERT_EQ(0, writer->fstat(&st));
  ASSERT_GT(st.st_blocks, 0);
  EXPECT_EQ(st.st_blocks * FileCachePool::kDiskBlockSize, FileCachePoolTest::total_used(&pool));
  EXPECT_EQ(0u, FileCachePoolTest::reserved(&pool));

  media->writer = nullptr;
  ASSERT_EQ(0, pool.evict("/data"));
  EXPECT_EQ(0, FileCachePoolTest::total_used(&pool));
}

TEST(CachePool, evict_open_failure_only_unlinks_closed_files) {
  struct Media : ForwardFS_Ownership {
    explicit Media(IFileSystem* fs) : ForwardFS_Ownership(fs, true) {}
    IFile* open(const char* path, int flags, mode_t mode) override {
      if (!(flags & O_CREAT) && strcmp(path, "/data") == 0) {
        LOG_ERROR_RETURN(EIO, nullptr, "injected open failure");
      }
      return m_fs->open(path, flags, mode);
    }
    bool failUnlink = true;
    int unlink(const char* path) override {
      if (failUnlink && strcmp(path, "/data") == 0) {
        failUnlink = false;
        LOG_ERROR_RETURN(EBUSY, -1, "injected unlink failure");
      }
      return m_fs->unlink(path);
    }
  };
  const std::string root = "ease/cache/evict_open_failure/";
  SetupTestDir(root);
  IFileSystem* media = new Media(new_localfs_adaptor(root.c_str(), ioengine_psync));
  FileCachePool pool(media, 1, 100'000'000, 0, 4096);
  pool.Init();
  auto store = pool.open("/data", O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, store);
  DEFER(if (store) store->release());
  char page[4096] = {};
  ASSERT_EQ(sizeof(page), store->pwrite(page, sizeof(page), 0));
  auto used = FileCachePoolTest::total_used(&pool);
  ASSERT_GT(used, 0);

  // Force eviction to reopen the file while a detached store is still live.
  auto handle = pool.open("/data", O_CREAT | O_RDWR, 0644);
  ASSERT_EQ(store, handle);
  handle->release(true);
  EXPECT_EQ(-1, pool.evict("/data"));
  EXPECT_EQ(EIO, errno);
  EXPECT_EQ(used, FileCachePoolTest::total_used(&pool));
  struct stat st = {};
  ASSERT_EQ(0, media->stat("/data", &st));
  EXPECT_EQ(sizeof(page), st.st_size);

  store->release();
  store = nullptr;
  EXPECT_EQ(-1, pool.evict("/data"));
  EXPECT_EQ(EBUSY, errno);
  EXPECT_EQ(used, FileCachePoolTest::total_used(&pool));

  // A full-capacity reservation must be able to retry the failed victim.
  ASSERT_TRUE(pool.reserveSpace(1ull << 30).held());
  EXPECT_EQ(0, FileCachePoolTest::total_used(&pool));
  EXPECT_FALSE(FileCachePoolTest::active(&pool, "/data"));
  EXPECT_EQ(-1, media->stat("/data", &st));
  EXPECT_EQ(ENOENT, errno);
}

TEST(CachePool, evict_stat_failure_preserves_usage) {
  struct Media : ForwardFS_Ownership {
    bool failStat = false;
    explicit Media(IFileSystem* fs) : ForwardFS_Ownership(fs, true) {}
    int stat(const char* path, struct stat* st) override {
      if (failStat && strcmp(path, "/data") == 0) {
        LOG_ERROR_RETURN(EIO, -1, "injected stat failure");
      }
      return m_fs->stat(path, st);
    }
  };
  const std::string root = "ease/cache/evict_stat_failure/";
  SetupTestDir(root);
  auto media = new Media(new_localfs_adaptor(root.c_str(), ioengine_psync));
  FileCachePool pool(media, 1, 100'000'000, 0, 4096);
  pool.Init();
  auto store = pool.open("/data", O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, store);
  DEFER(store->release());
  char page[4096] = {};
  ASSERT_EQ(sizeof(page), store->pwrite(page, sizeof(page), 0));
  auto used = FileCachePoolTest::total_used(&pool);
  ASSERT_GT(used, 0);
  media->failStat = true;
  EXPECT_EQ(-1, pool.evict("/data"));
  EXPECT_EQ(EIO, errno);
  EXPECT_EQ(used, FileCachePoolTest::total_used(&pool));
  media->failStat = false;
  ASSERT_EQ(0, pool.evict("/data"));
  EXPECT_EQ(0, FileCachePoolTest::total_used(&pool));
}

// Only the free-space probe is simulated. The only reclaimable file is
// the destination of the next refill.
TEST(CachePool, reservation_can_evict_its_own_file) {
  struct Media : ForwardFS_Ownership {
    explicit Media(IFileSystem* fs) : ForwardFS_Ownership(fs, true) {}
    int statvfs(const char*, struct statvfs* st) override {
      struct stat data = {};
      if (m_fs->stat("/data", &data) != 0) return -1;
      *st = {};
      st->f_frsize = 4096;
      st->f_bavail = data.st_blocks ? 8 : 10;
      return 0;
    }
  };
  constexpr size_t kPage = 4096;
  const std::string root = "ease/cache/reserve_self/";
  SetupTestDir(root);
  auto media = new Media(new_localfs_adaptor(root.c_str(), ioengine_psync));
  AlignedAlloc alloc(kPage);
  auto fs = new_full_file_cached_fs(nullptr, media, kPage, 1, 100'000'000, 8 * kPage, &alloc, 0);
  ASSERT_NE(nullptr, fs);
  DEFER(delete fs);
  auto pool = static_cast<FileCachePool*>(fs->get_pool());
  auto store = pool->open("/data", O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, store);
  DEFER(store->release());
  char data[2 * kPage];
  memset(data, 'a', sizeof(data));
  iovec buf{data, sizeof(data)};
  ASSERT_EQ(sizeof(data), store->do_pwritev2(&buf, 1, 0, 0));
  using T = FileCachePoolTest;
  const auto used = T::total_used(pool);
  ASSERT_GT(used, 0);
  // An impossible request must not discard the old data.
  EXPECT_FALSE(pool->reserveSpace(used + kPage).held());
  EXPECT_EQ(ENOSPC, errno);
  EXPECT_EQ(used, T::total_used(pool));

  // A one-page refill fits after evicting the first two pages.
  buf.iov_len = kPage;
  memset(data, 'b', kPage);
  ASSERT_EQ(kPage, store->do_pwritev2(&buf, 1, sizeof(data), 0));
  EXPECT_EQ(0u, T::reserved(pool));
  struct stat st = {};
  ASSERT_EQ(0, store->fstat(&st));
  EXPECT_EQ(st.st_blocks * FileCachePool::kDiskBlockSize, T::total_used(pool));
  EXPECT_EQ(2 * kPage, store->queryRefillRange(0, 2 * kPage).second);
  char result[kPage] = {};
  iovec readBuf{result, sizeof(result)};
  ASSERT_EQ(kPage, store->do_preadv2(&readBuf, 1, sizeof(data), 0));
  EXPECT_EQ(0, memcmp(data, result, kPage));
}

// On a size-limited tmpfs the write path keeps free space at or above
// diskAvailInBytes, evicting closed files or refusing the write.
TEST(CachePool, write_path_keeps_disk_above_floor) {
  // The tmpfs holds both the cache directory and files outside of it.
  const std::string tmpRoot = "ease/cache/disk_floor/";
  const std::string cacheRoot = tmpRoot + "cache/";
  const uint64_t kMiB = 1024 * 1024;
  const uint64_t kFloor = 8 * kMiB;
  SetupTestDir(tmpRoot);
  if (system(("mount -t tmpfs -o size=32m tmpfs " + tmpRoot).c_str()) != 0) {
    fprintf(stderr, "  [ SKIPPED ] cannot mount tmpfs at %s\n", tmpRoot.c_str());
    return;
  }
  DEFER({ EXPECT_NE(-1, system(("umount " + tmpRoot).c_str())); });
  ASSERT_NE(-1, system(("mkdir -p " + cacheRoot).c_str()));

  auto makePool = [&]() {
    // tmpfs does not support O_DIRECT, so no libaio engine here.
    auto mediaFs = new_localfs_adaptor(cacheRoot.c_str(), ioengine_psync);
    auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
    return new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024, 1,
        1000 * 1000 * 1, kFloor, nullptr, 0, nullptr, 1000);
  };
  AlignedAlloc alloc(4 * 1024);
  {
    // 32 MiB disk, 8 MiB floor: 30 MiB of writes fit only by evicting.
    auto roCachedFs = makePool();
    DEFER(delete roCachedFs);
    auto pool = roCachedFs->get_pool();
    for (int i = 0; i < 30; i++) {
      auto name = "/file_" + std::to_string(i);
      EXPECT_EQ((ssize_t)kMiB, writeCachedMiB(pool, &alloc, name)) << name;
      EXPECT_GE(fsAvail(tmpRoot.c_str()), kFloor) << "after writing " << name;
    }
  }
  ASSERT_NE(-1, system(("rm -rf " + cacheRoot + "*").c_str()));
  {
    const std::string external = tmpRoot + "external";
    ASSERT_EQ(0, system(("dd if=/dev/zero of=" + external + " bs=1M count=23").c_str()));
    auto roCachedFs = makePool();
    DEFER(delete roCachedFs);
    auto pool = static_cast<FileCachePool*>(roCachedFs->get_pool());
    {
      auto inFlight = pool->reserveSpace(kMiB);
      ASSERT_TRUE(inFlight.held());
      EXPECT_EQ(-1, writeCachedMiB(pool, &alloc, "/x"));
      EXPECT_EQ(ENOSPC, errno);
      EXPECT_EQ(kMiB, FileCachePoolTest::reserved(pool));
      EXPECT_EQ(0, FileCachePoolTest::total_used(pool));
    }
    EXPECT_EQ(0u, FileCachePoolTest::reserved(pool));
    EXPECT_EQ((ssize_t)kMiB, writeCachedMiB(pool, &alloc, "/x"));
    EXPECT_GE(fsAvail(tmpRoot.c_str()), kFloor);
  }
}

TEST(CachePool, test_demote_threshold) {
  std::string root = "ease/cache/test_demote_threshold/";
  SetupTestDir(root);
  const size_t demoteThreshold = 10;
  const size_t fileNum = 100;

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });
  using T = FileCachePoolTest;

  auto pool = dynamic_cast<FileCachePool*>(cachePool);
  ASSERT_NE(nullptr, pool);
  T::set_demote_threshold(pool, demoteThreshold);

  for (size_t i = 0; i < fileNum; i++) {
    photon::thread_usleep(100);
    std::string name = "/f" + std::to_string(i);
    ASSERT_TRUE(openClose(pool, name.c_str()));
  }

  EXPECT_LE(T::active_size(pool), demoteThreshold);
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum);

  // first fileNum-demoteThreshold files are in inactive or idle
  for (size_t i = 0; i < fileNum - demoteThreshold; i++) {
    std::string name = "/f" + std::to_string(i);
    EXPECT_TRUE(T::inactive(pool, name) || T::idle(pool, name));
    EXPECT_FALSE(T::active(pool, name));
  }
  // last demoteThreshold files are in active
  for (size_t i = fileNum - demoteThreshold; i < fileNum; i++) {
    std::string name = "/f" + std::to_string(i);
    EXPECT_TRUE(T::active(pool, name));
    EXPECT_FALSE(T::inactive(pool, name));
  }
  // re-open /f0 — must promote to active
  ASSERT_TRUE(openClose(pool, "/f0"));
  EXPECT_TRUE(T::active(pool, "/f0"));
  EXPECT_FALSE(T::inactive(pool, "/f0"));

  EXPECT_LE(T::active_size(pool), demoteThreshold);
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum);

  // random access
  for (size_t i = 0; i < 100; i++) {
    int r = rand() % fileNum;
    std::string name = "/f" + std::to_string(r);
    ASSERT_TRUE(openClose(pool, name.c_str()));

    if (rand() % 3 == 0) {
      EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum);
    }
  }
}

TEST(CachePool, three_tier_cascade) {
  std::string root = "ease/cache/three_tier_cascade/";
  SetupTestDir(root);
  const size_t activeLimit = 5;
  const size_t inactiveLimit = 10;
  const size_t fileNum = 30;

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });
  using T = FileCachePoolTest;

  auto pool = dynamic_cast<FileCachePool*>(cachePool);
  ASSERT_NE(nullptr, pool);
  T::set_demote_threshold(pool, activeLimit);
  T::set_inactive_demote_threshold(pool, inactiveLimit);

  // Open 30 files sequentially — forces cascade: active → inactive → idle
  // Sleep between opens must exceed storeCacheTTLUsecs (1ms) so that each
  // store expires before the next open, allowing demoteToInactive to run.
  for (size_t i = 0; i < fileNum; i++) {
    photon::thread_usleep(1500);
    std::string name = "/f" + std::to_string(i);
    ASSERT_TRUE(openClose(pool, name.c_str()));
  }

  // --- 1. Verify tier sizes ---
  EXPECT_LE(T::active_size(pool), activeLimit);
  EXPECT_LE(T::inactive_size(pool), inactiveLimit);
  EXPECT_GT(T::idle_size(pool), 0u);
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum);

  // Earliest files in idle, middle in inactive, latest in active
  size_t expectedIdle = fileNum - activeLimit - inactiveLimit;
  EXPECT_EQ(T::idle_size(pool), expectedIdle);
  for (size_t i = 0; i < expectedIdle; i++) {
    std::string name = "/f" + std::to_string(i);
    EXPECT_TRUE(T::idle(pool, name)) << name << " should be in idle tier";
  }
  for (size_t i = expectedIdle; i < fileNum - activeLimit; i++) {
    std::string name = "/f" + std::to_string(i);
    EXPECT_TRUE(T::inactive(pool, name)) << name << " should be in inactive tier";
  }
  for (size_t i = fileNum - activeLimit; i < fileNum; i++) {
    std::string name = "/f" + std::to_string(i);
    EXPECT_TRUE(T::active(pool, name)) << name << " should be in active tier";
  }

  // --- 2. Promote from idle → active ---
  ASSERT_TRUE(T::idle(pool, "/f0"));
  ASSERT_TRUE(openClose(pool, "/f0"));
  EXPECT_TRUE(T::active(pool, "/f0"));
  EXPECT_FALSE(T::idle(pool, "/f0"));
  EXPECT_FALSE(T::inactive(pool, "/f0"));
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum);

  // --- 3. Promote from inactive → active ---
  std::string inactiveName;
  for (size_t i = 0; i < fileNum; i++) {
    std::string name = "/f" + std::to_string(i);
    if (T::inactive(pool, name)) { inactiveName = name; break; }
  }
  ASSERT_FALSE(inactiveName.empty());
  ASSERT_TRUE(openClose(pool, inactiveName.c_str()));
  EXPECT_TRUE(T::active(pool, inactiveName));
  EXPECT_FALSE(T::inactive(pool, inactiveName));
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum);

  // --- 4. Evict from idle ---
  std::string idleName;
  for (size_t i = 0; i < fileNum; i++) {
    std::string name = "/f" + std::to_string(i);
    if (T::idle(pool, name)) { idleName = name; break; }
  }
  ASSERT_FALSE(idleName.empty());
  size_t idleBefore = T::idle_size(pool);
  ASSERT_EQ(0, pool->evict(idleName));
  EXPECT_FALSE(T::idle(pool, idleName));
  EXPECT_FALSE(T::inactive(pool, idleName));
  EXPECT_FALSE(T::active(pool, idleName));
  EXPECT_EQ(T::idle_size(pool), idleBefore - 1);
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum - 1);

  // --- 5. Evict from inactive ---
  inactiveName.clear();
  for (size_t i = 0; i < fileNum; i++) {
    std::string name = "/f" + std::to_string(i);
    if (T::inactive(pool, name)) { inactiveName = name; break; }
  }
  ASSERT_FALSE(inactiveName.empty());
  size_t inactiveBefore = T::inactive_size(pool);
  ASSERT_EQ(0, pool->evict(inactiveName));
  EXPECT_FALSE(T::inactive(pool, inactiveName));
  EXPECT_EQ(T::inactive_size(pool), inactiveBefore - 1);
  EXPECT_EQ(T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool), fileNum - 2);

  // --- 6. Random access preserves invariant ---
  // Skip evicted files to avoid re-creating cache entries.
  std::set<std::string> evicted;
  evicted.insert(idleName);
  evicted.insert(inactiveName);
  size_t totalFiles = fileNum - evicted.size();
  for (size_t i = 0; i < 200; i++) {
    int r = rand() % fileNum;
    std::string name = "/f" + std::to_string(r);
    if (evicted.count(name)) continue;
    openClose(pool, name.c_str());
    if (i % 10 == 0) {
      photon::thread_usleep(1500);
      size_t total = T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool);
      EXPECT_EQ(total, totalFiles);
    }
  }
}

TEST(CachePool, evict_by_size_cold_first) {
  std::string root = "ease/cache/evict_by_size_cold_first/";
  SetupTestDir(root);
  const uint64_t capacityGB = 1;
  const size_t activeLimit = 5;
  const size_t inactiveLimit = 10;
  const size_t fileNum = 40;
  const size_t fileSizeMB = 60;
  const size_t fileSizeBytes = fileSizeMB * 1024 * 1024;

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      capacityGB, 0, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });
  using T = FileCachePoolTest;

  auto pool = dynamic_cast<FileCachePool*>(cachePool);
  ASSERT_NE(nullptr, pool);
  T::set_demote_threshold(pool, activeLimit);
  T::set_inactive_demote_threshold(pool, inactiveLimit);

  IOVector buffer(*cacheAllocator);
  buffer.push_back(fileSizeBytes);

  for (size_t i = 0; i < fileNum; i++) {
    photon::thread_usleep(1500);
    std::string name = "/g" + std::to_string(i);
    auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
    ASSERT_NE(nullptr, store);
    store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    store->release();
  }

  // After writing 40 x 60MB = 2.4GB with 1GB capacity, eviction should have
  // kicked in.  Cold tiers (idle first, then inactive) are evicted before active.
  EXPECT_LE(T::active_size(pool), activeLimit);
  size_t totalRemaining = T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool);
  EXPECT_LT(totalRemaining, fileNum);

  // The most recent active files must survive eviction
  for (size_t i = fileNum - activeLimit; i < fileNum; i++) {
    std::string name = "/g" + std::to_string(i);
    EXPECT_TRUE(T::active(pool, name)) << name << " should still be in active";
  }

  // Idle tier should be drained first — if any files remain in cold tiers,
  // idle should have fewer or equal entries compared to inactive.
  EXPECT_LE(T::idle_size(pool), T::inactive_size(pool));

  // Write one more file to trigger another round of eviction
  std::string name = "/g" + std::to_string(fileNum);
  auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, store);
  store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
  store->release();

  // Active files must still survive after the extra eviction round
  for (size_t i = fileNum - activeLimit; i < fileNum; i++) {
    std::string name = "/g" + std::to_string(i);
    bool existed = T::active(pool, name) || T::inactive(pool, name);
    EXPECT_TRUE(existed) << name << " must still exist";
  }
}

static int64_t get_physical_memory_KiB() {
  FILE *file = fopen("/proc/self/status", "r");
  if (file == NULL) {
    return -1;
  }

  int64_t result = -1;
  char line[128];

  while (fgets(line, 128, file) != nullptr) {
    if (strncmp(line, "VmRSS:", 6) == 0) {
      int len = strlen(line);

      const char *p = line;
      for (; *p && !std::isdigit(*p); ++p) {
      }

      line[len - 3] = 0;
      result = atoll(p);
      break;
    }
  }

  fclose(file);
  return result;
}

TEST(CachePool, DISABLED_test_mem_usage) {
  std::string root = "ease/cache/test_mem_usage/";
  SetupTestDir(root);
  const uint64_t capacityGB = 1;
  const size_t fileNum = 10'000'000;
  const size_t activeNum = 100'000;

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      capacityGB, 0, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });
  using T = FileCachePoolTest;
  auto pool = dynamic_cast<FileCachePool*>(cachePool);

  auto before_mem_usage = get_physical_memory_KiB();
  LOG_INFO("Physical memory usage before: ` KiB.", before_mem_usage);

  const int fileNameLength = 45;
  for (size_t i = 0; i < fileNum; i++) {
    std::string name = "/" + std::to_string(i);
    name += std::string(fileNameLength - name.length(), 'a');
    auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
    ASSERT_NE(nullptr, store);
    store->release();
    if (i % 100'000 == 0) {
      LOG_INFO("Opened ` files. current: ` KiB.", i+1, get_physical_memory_KiB());
      LOG_INFO("active size `, inactive size `", T::active_size(pool), T::inactive_size(pool));
    }
  }
  EXPECT_EQ(activeNum, T::active_size(pool));
  EXPECT_EQ(fileNum - activeNum, T::inactive_size(pool) + T::idle_size(pool));

  photon::thread_sleep(10);
#if defined(__linux__) && defined(__GLIBC__)
  malloc_trim(0);
#endif
  photon::thread_sleep(10);

  auto after_mem_usage = get_physical_memory_KiB();
  LOG_INFO("Physical memory usage after: ` KiB.", after_mem_usage);
  auto diff = after_mem_usage - before_mem_usage;
  LOG_INFO("Physical memory usage diff: ` KiB.", diff);
}

static void refillRangeDeterministic(bool useShm) {
  std::string root = useShm
      ? "/dev/shm/ease/cache/refill_range_det/"
      : "ease/cache/refill_range_det/";
  if (useShm && !RequireShmAvailable(144ull * 1024 * 1024)) return;
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, mediaFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  const size_t refillUnit = 1024 * 1024;
  auto fileName = "/range_det_file";
  auto cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, cacheStore);
  cacheStore->set_actual_size(200 * refillUnit);

  // Write [0, 1MB)
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    EXPECT_EQ(ret, (ssize_t)refillUnit);
  }
  // Write [2MB, 3MB)
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 2 * refillUnit, 0);
    EXPECT_EQ(ret, (ssize_t)refillUnit);
  }
  // Write [5MB, 6MB)
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 5 * refillUnit, 0);
    EXPECT_EQ(ret, (ssize_t)refillUnit);
  }

  // queryRefillRange(0, 10MB): outer refill region is [1MB, 10MB);
  // [0,1MB) is filled so left edge is trimmed, right edge is past last data,
  // interior gaps are ignored to match fiemap-path semantics.
  auto r1 = cacheStore->queryRefillRange(0, 10 * refillUnit);
  EXPECT_EQ(r1.first, (off_t)(1 * refillUnit));
  EXPECT_EQ(r1.second, (size_t)(9 * refillUnit));

  // queryRefillRange(2MB, 1MB): fully covered
  auto r2 = cacheStore->queryRefillRange(2 * refillUnit, refillUnit);
  EXPECT_EQ(r2.first, 0);
  EXPECT_EQ(r2.second, 0ULL);

  // queryRefillRange(3MB, 3MB): first hole is [3MB, 5MB)
  auto r3 = cacheStore->queryRefillRange(3 * refillUnit, 3 * refillUnit);
  EXPECT_EQ(r3.first, (off_t)(3 * refillUnit));
  EXPECT_EQ(r3.second, (size_t)(2 * refillUnit));

  // queryRefillRange(5MB, 1MB): fully covered
  auto r4 = cacheStore->queryRefillRange(5 * refillUnit, refillUnit);
  EXPECT_EQ(r4.first, 0);
  EXPECT_EQ(r4.second, 0ULL);

  // queryRefillRange(6MB, 4MB): all hole
  auto r5 = cacheStore->queryRefillRange(6 * refillUnit, 4 * refillUnit);
  EXPECT_EQ(r5.first, (off_t)(6 * refillUnit));
  EXPECT_EQ(r5.second, (size_t)(4 * refillUnit));

  cacheStore->release();
}

static void refillRangeRandom(bool useShm) {
  std::string root = useShm
      ? "/dev/shm/ease/cache/refill_range_rand/"
      : "ease/cache/refill_range_rand/";
  if (useShm && !RequireShmAvailable(240ull * 1024 * 1024)) return;
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, mediaFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  const size_t refillUnit = 1024 * 1024;
  const size_t totalBlocks = 100;
  auto fileName = "/range_rand_file";
  auto cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, cacheStore);
  cacheStore->set_actual_size(totalBlocks * refillUnit);

  // Track which blocks are filled (by refillUnit granularity)
  std::vector<bool> filled(totalBlocks, false);
  std::mt19937 rng(42);

  // Helper: compute outer refill region for [startBlock, startBlock+count).
  // Matches fiemap-path semantics: trim filled prefix from the left edge and
  // filled suffix from the right edge; interior gaps are ignored.
  auto findRefillRange = [&](size_t startBlock, size_t count) -> std::pair<off_t, size_t> {
    size_t endBlock = startBlock + count;
    if (endBlock > totalBlocks) endBlock = totalBlocks;
    if (startBlock >= endBlock) return {0, 0};
    size_t outLeft = startBlock;
    size_t outRight = endBlock;
    while (outLeft < outRight && filled[outLeft]) outLeft++;
    while (outRight > outLeft && filled[outRight - 1]) outRight--;
    if (outLeft >= outRight) return {0, 0};
    return {(off_t)(outLeft * refillUnit), (size_t)((outRight - outLeft) * refillUnit)};
  };

  for (int iter = 0; iter < 80; iter++) {
    LOG_INFO("Iter `", iter);
    // Pick a random unfilled block to write
    std::vector<size_t> unfilled;
    for (size_t b = 0; b < totalBlocks; b++) {
      if (!filled[b]) unfilled.push_back(b);
    }
    if (unfilled.empty()) break;

    // Pick start from unfilled blocks
    size_t startIdx = rng() % unfilled.size();
    size_t startBlock = unfilled[startIdx];
    size_t writeCount = 1 + rng() % 3;
    if (startBlock + writeCount > totalBlocks)
      writeCount = totalBlocks - startBlock;

    // Write writeCount blocks starting at startBlock
    for (size_t w = 0; w < writeCount; w++) {
      LOG_INFO("writeCount `", w);
      size_t blk = startBlock + w;
      if (blk >= totalBlocks) break;
      if (!filled[blk]) {
        IOVector buffer(*cacheAllocator);
        buffer.push_back(refillUnit);
        auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(),
                                           blk * refillUnit, 0);
        EXPECT_EQ(ret, (ssize_t)refillUnit);
        filled[blk] = true;
      }
    }

    // Random query and verify
    size_t qStart = rng() % totalBlocks;
    size_t qCount = 1 + rng() % 10;
    if (qStart + qCount > totalBlocks) qCount = totalBlocks - qStart;

    auto expected = findRefillRange(qStart, qCount);
    auto actual = cacheStore->queryRefillRange(qStart * refillUnit, qCount * refillUnit);
    EXPECT_EQ(actual.first, expected.first)
        << "iter=" << iter << " qStart=" << qStart << " qCount=" << qCount;
    EXPECT_EQ(actual.second, expected.second)
        << "iter=" << iter << " qStart=" << qStart << " qCount=" << qCount;
  }

  cacheStore->release();
}

static void refillRangeEvictWhileOpen(bool useShm) {
  std::string root = useShm
      ? "/dev/shm/ease/cache/refill_range_evict/"
      : "ease/cache/refill_range_evict/";
  if (useShm && !RequireShmAvailable(144ull * 1024 * 1024)) return;
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, mediaFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  const size_t refillUnit = 1024 * 1024;
  auto fileName = "/range_evict_file";
  auto cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, cacheStore);
  cacheStore->set_actual_size(20 * refillUnit);

  // Write [0, 1MB) and [1MB, 2MB)
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(2 * refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    EXPECT_EQ(ret, (ssize_t)(2 * refillUnit));
  }

  // Write more: [3MB, 4MB), [4MB, 5MB)
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(2 * refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 3 * refillUnit, 0);
    EXPECT_EQ(ret, (ssize_t)(2 * refillUnit));
  }

  // Verify: queryRefillRange(0, 5MB) -> first hole is [2MB, 3MB)
  auto r1 = cacheStore->queryRefillRange(0, 5 * refillUnit);
  EXPECT_EQ(r1.first, (off_t)(2 * refillUnit));
  EXPECT_EQ(r1.second, (size_t)(1 * refillUnit));

  // Verify: queryRefillRange(3MB, 2MB) -> fully covered
  auto r2 = cacheStore->queryRefillRange(3 * refillUnit, 2 * refillUnit);
  EXPECT_EQ(r2.first, 0);
  EXPECT_EQ(r2.second, 0ULL);

  // Evict without releasing cacheStore
  EXPECT_EQ(0, cachePool->evict(fileName));

  // After eviction: all ranges should be holes
  auto r3 = cacheStore->queryRefillRange(0, 5 * refillUnit);
  EXPECT_EQ(r3.first, (off_t)0);
  EXPECT_EQ(r3.second, (size_t)(5 * refillUnit));

  // Re-write [1MB, 2MB)
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 1 * refillUnit, 0);
    EXPECT_EQ(ret, (ssize_t)refillUnit);
  }

  // Verify: queryRefillRange(0, 5MB) -> outer refill region is [0, 5MB);
  // [1MB, 2MB) is in the middle and is ignored under fiemap-path semantics.
  auto r4 = cacheStore->queryRefillRange(0, 5 * refillUnit);
  EXPECT_EQ(r4.first, (off_t)0);
  EXPECT_EQ(r4.second, (size_t)(5 * refillUnit));

  // Verify: queryRefillRange(1MB, 1MB) -> fully covered
  auto r5 = cacheStore->queryRefillRange(1 * refillUnit, refillUnit);
  EXPECT_EQ(r5.first, 0);
  EXPECT_EQ(r5.second, 0ULL);

  // Verify: queryRefillRange(2MB, 3MB) -> [2MB, 5MB) all hole
  auto r6 = cacheStore->queryRefillRange(2 * refillUnit, 3 * refillUnit);
  EXPECT_EQ(r6.first, (off_t)(2 * refillUnit));
  EXPECT_EQ(r6.second, (size_t)(3 * refillUnit));

  cacheStore->release();
}

static void refillRangeNonAlignedTail(bool useShm) {
  std::string root = useShm
      ? "/dev/shm/ease/cache/refill_range_unaligned/"
      : "ease/cache/refill_range_unaligned/";
  if (useShm && !RequireShmAvailable(144ull * 1024 * 1024)) return;
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, mediaFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  const size_t refillUnit = 1024 * 1024;
  const off_t tailSize = 5000;  // not a multiple of 4K (4096)
  const off_t fileSize = 2 * (off_t)refillUnit + tailSize;
  auto fileName = "/range_unaligned_file";
  auto cacheStore = cachePool->open(fileName, O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, cacheStore);
  cacheStore->set_actual_size(fileSize);

  // Fill [0, 2MB): aligned bulk write
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(2 * refillUnit);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    EXPECT_EQ(ret, (ssize_t)(2 * refillUnit));
  }
  // Fill [2MB, 2MB+5000): non-4K-aligned tail write
  {
    IOVector buffer(*cacheAllocator);
    buffer.push_back(tailSize);
    auto ret = cacheStore->do_pwritev2(buffer.iovec(), buffer.iovcnt(),
                                       2 * refillUnit, 0);
    EXPECT_EQ(ret, (ssize_t)tailSize);
  }

  // Query the exact filled range [0, fileSize) — should be fully covered.
  // Before the fix, align_up(fileSize, 4K) overshoots EOF and the
  // beyond-EOF space is misidentified as a hole → returns {2MB, 1MB}.
  auto r1 = cacheStore->queryRefillRange(0, static_cast<size_t>(fileSize));
  EXPECT_EQ(r1.first, 0);
  EXPECT_EQ(r1.second, 0ULL);

  // Query the partial-block tail [2MB, 2MB+5000) — should be fully covered.
  auto r2 = cacheStore->queryRefillRange(2 * refillUnit, tailSize);
  EXPECT_EQ(r2.first, 0);
  EXPECT_EQ(r2.second, 0ULL);

  // Query the last 4K block straddling the partial tail [2MB-4096, 2MB+5000):
  // all within the filled region, should be fully covered.
  auto r3 = cacheStore->queryRefillRange(2 * refillUnit - 4096, 4096 + tailSize);
  EXPECT_EQ(r3.first, 0);
  EXPECT_EQ(r3.second, 0ULL);

  // Now evict [1MB, 2MB) to create a hole before the tail.
  EXPECT_EQ(0, cacheStore->evict(1 * refillUnit, refillUnit));

  // Query [1MB, fileSize): first hole is [1MB, 2MB), tail [2MB, 2MB+5000)
  // is filled.  Outer refill region is exactly [1MB, 2MB).
  auto r4 = cacheStore->queryRefillRange(1 * refillUnit,
                                         static_cast<size_t>(fileSize) - 1 * refillUnit);
  EXPECT_EQ(r4.first, (off_t)(1 * refillUnit));
  EXPECT_EQ(r4.second, (size_t)(1 * refillUnit));

  cacheStore->release();
}

TEST(CachePool, refill_range_deterministic) {
  refillRangeDeterministic(true);
  refillRangeDeterministic(false);
}

TEST(CachePool, refill_range_random) {
  refillRangeRandom(true);
  refillRangeRandom(false);
}

TEST(CachePool, refill_range_evict_while_open) {
  refillRangeEvictWhileOpen(true);
  refillRangeEvictWhileOpen(false);
}

TEST(CachePool, refill_range_non_aligned_tail) {
  refillRangeNonAlignedTail(true);
  refillRangeNonAlignedTail(false);
}

TEST(CachePool, eviction_with_deleted_cache_dir) {
  std::string root = "ease/cache/evict_dir_deleted/";
  SetupTestDir(root);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_libaio);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  // capacity=1GB (waterMark≈900MB, riskMark≈950MB), short store TTL (1ms)
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 100 * 1000 * 1000, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000);
  auto cachePool = roCachedFs->get_pool();
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  const size_t fileSize = 100 * 1024 * 1024;
  IOVector buffer(*cacheAllocator);
  buffer.push_back(fileSize);

  // Phase 1: write 600MB (below riskMark, no eviction yet)
  for (int i = 0; i < 6; i++) {
    std::string name = "/file_" + std::to_string(i);
    auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
    ASSERT_NE(nullptr, store);
    store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    store->release();
  }

  // Wait for first batch stores to expire from ObjectCache
  photon::thread_usleep(100 * 1000);

  // Externally delete all cached files
  std::string cmd = "rm -rf " + root + "*";
  ASSERT_NE(-1, system(cmd.c_str()));

  // Phase 2: keep writing — totalUsed_ will exceed riskMark (~950MB),
  // updateSpace triggers eviction which tries to open the deleted files.
  // Must not crash.
  for (int i = 6; i < 12; i++) {
    std::string name = "/file_" + std::to_string(i);
    auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
    ASSERT_NE(nullptr, store);
    store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
    store->release();
  }
}

// Multi-vCPU stress: every thread does a random mix of open/write/read/evict/
// forceRecycle at random offsets over a shared small file set, hammering one
// FileCachePool across N vCPUs. This maximizes per-file rangeLock contention and
// interleaving (read-vs-evict on the range lock, evict-while-open, write-vs-evict,
// concurrent do_open->demoteToCold). Must not crash, hang, corrupt metadata,
// or drift totalUsed_ negative.
TEST(CachePool, concurrent_stress) {
  const int kVcpus = 6;
  const int kThreads = 24;
  const int kIters = 1000;
  const int kNameCount = 6;          // small set => heavy per-file contention
  const size_t kPage = 4 * 1024;
  const size_t kFileSize = 1 << 20;  // 1 MiB logical size per file
  const size_t kMaxWrite = 64 * 1024;
  const int kOffSlots = kFileSize / kMaxWrite;

  std::string root = "ease/cache/concurrent_stress/";
  SetupTestDir(root);
  // psync: plain syscalls, safe across vCPUs without a per-vCPU IO engine.
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto cachePool = roCachedFs->get_pool();
  auto pool = dynamic_cast<FileCachePool*>(cachePool);
  ASSERT_NE(nullptr, pool);
  DEFER({ delete cacheAllocator; delete roCachedFs; });

  ASSERT_EQ(0, photon_std::work_pool_init(kVcpus, photon::INIT_EVENT_DEFAULT,
                                          photon::INIT_IO_NONE));
  DEFER(photon_std::work_pool_fini());

  // open(O_CREAT) must always succeed; a null store signals a real problem.
  std::atomic<int> open_failures{0};
  auto worker = [&](int tid) {
    std::mt19937 rng(0x9e3779b9u ^ (uint32_t)tid);  // per-thread, no shared rand()
    IOVector buffer(*cacheAllocator);
    buffer.push_back(kMaxWrite);
    for (int it = 0; it < kIters; it++) {
      std::string name = "/f_" + std::to_string(rng() % kNameCount);
      auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
      if (!store) { open_failures.fetch_add(1); continue; }
      DEFER(store->release());
      store->set_actual_size(kFileSize);
      off_t off = (off_t)(rng() % kOffSlots) * kMaxWrite;  // 64K-aligned
      switch (rng() % 10) {
        case 0: case 1: case 2: case 3: case 4:  // write (ENOSPC ok)
          store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), off, 0);
          break;
        case 5: case 6: case 7:                  // read
          store->do_preadv2(buffer.iovec(), buffer.iovcnt(), off, 0);
          break;
        case 8:                                  // evict while we hold it open
          cachePool->evict(name.c_str());
          break;
        default:                                 // full recycle sweep
          pool->forceRecycle();
      }
    }
  };

  std::vector<photon_std::thread> threads;
  for (int i = 0; i < kThreads; i++) threads.emplace_back(worker, i);
  for (auto& t : threads) t.join();

  // Drain, then check invariants once quiesced.
  pool->forceRecycle();
  EXPECT_EQ(0, open_failures.load());
  EXPECT_EQ(0u, FileCachePoolTest::reserved(pool));
  int64_t actual = 0;
  for (int i = 0; i < kNameCount; i++) {
    struct stat st = {};
    auto name = "/f_" + std::to_string(i);
    ASSERT_EQ(0, mediaFs->stat(name.c_str(), &st));
    actual += st.st_blocks * FileCachePool::kDiskBlockSize;
  }
  EXPECT_EQ(actual, FileCachePoolTest::total_used(pool));
  // Each name lives in at most one tier.
  size_t totalEntries = FileCachePoolTest::active_size(pool) +
                        FileCachePoolTest::inactive_size(pool) +
                        FileCachePoolTest::idle_size(pool);
  EXPECT_LE(totalEntries, (size_t)kNameCount);
  // Every file must still be openable/usable after the storm.
  IOVector buf(*cacheAllocator);
  buf.push_back(kPage);
  for (int i = 0; i < kNameCount; i++) {
    std::string name = "/f_" + std::to_string(i);
    auto store = cachePool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
    ASSERT_NE(nullptr, store);
    store->set_actual_size(kFileSize);
    EXPECT_GE(store->do_preadv2(buf.iovec(), buf.iovcnt(), 0, 0), 0);
    store->release();
  }
}

// A cache hit must never return zeroed or torn pages: readers verify the content of
// every reported hit while holes are punched and refilled concurrently.
static void readHitDuringEvict(bool useShm, int evictors, int regions) {
  const size_t kPage = 4 * 1024;
  const size_t kHole = 64 * 1024;
  const size_t kFileSize = 4 * 1024 * 1024;
  const int kReaders = 6;
  const int kEvicts = 4000;
  if (useShm && !RequireShmAvailable(16ull * 1024 * 1024)) return;
  std::string root = useShm ? "/dev/shm/ease/cache/read_during_evict/" :
                              "ease/cache/read_during_evict/";
  std::string srcRoot = useShm ? "/dev/shm/ease/cache/read_during_evict_src/" :
                                 "ease/cache/read_during_evict_src/";
  SetupTestDir(root);
  SetupTestDir(srcRoot);
  auto srcFs = new_localfs_adaptor(srcRoot.c_str(), ioengine_psync);
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, kPage, true, true);
  auto cacheAllocator = new AlignedAlloc(kPage);
  // This test needs a working set of only a few MiB, not a 128 MiB disk floor.
  auto roCachedFs = new_full_file_cached_fs(srcFs, alignFs, 1024 * 1024, 1,
      1000 * 1000 * 1, 0, cacheAllocator, 0);
  DEFER({ delete cacheAllocator; delete roCachedFs; delete srcFs; });

  // Non-zero content so a zero-filled page is recognizable.
  auto byte_at = [](off_t pos) { return (uint8_t)(pos % 251 + 1); };
  auto srcFile = srcFs->open("/data", O_CREAT | O_WRONLY | O_TRUNC, 0644);
  ASSERT_NE(nullptr, srcFile);
  {
    std::vector<uint8_t> page(kPage);
    for (off_t off = 0; off < (off_t)kFileSize; off += (off_t)kPage) {
      for (size_t j = 0; j < kPage; j++) page[j] = byte_at(off + j);
      ASSERT_EQ((ssize_t)kPage, srcFile->pwrite(page.data(), kPage, off));
    }
    delete srcFile;
  }

  auto store = roCachedFs->get_pool()->open("/data", O_CREAT | O_RDWR, 0644);
  ASSERT_NE(nullptr, store);
  DEFER(store->release());
  store->set_src_fs(srcFs);
  store->set_page_size(kPage);
  store->set_allocator(cacheAllocator);
  store->set_actual_size(kFileSize);

  std::atomic<uint64_t> hits{0};
  auto check = [&](IOVector& buf, off_t off) {
    size_t j = 0;
    for (auto& iov : buf) {
      auto p = (const uint8_t*)iov.iov_base;
      for (size_t k = 0; k < iov.iov_len; k++, j++) {
        auto expected = byte_at(off + j);
        if (p[k] != expected) {
          ADD_FAILURE() << "Cache hit data mismatch: offset=" << off + j
                        << ", expected byte=" << static_cast<int>(expected)
                        << ", actual byte=" << static_cast<int>(p[k]);
          return false;
        }
      }
    }
    return true;
  };
  // Readers and evictors on their own vCPUs so they truly overlap each other.
  ASSERT_EQ(0, photon_std::work_pool_init(kReaders + evictors));
  DEFER(photon_std::work_pool_fini());
  std::atomic<int> evictorsDone{0};
  {
    std::atomic<bool> stop{false};
    std::vector<photon_std::thread> threads;
    DEFER({
      stop = true;
      for (auto& t : threads) t.join();
    });
    auto reader = [&](uint32_t seed) {
      std::mt19937 rng(seed);
      IOVector buf(*cacheAllocator);
      buf.push_back(kPage);
      while (!stop) {
        off_t off = (off_t)(rng() % (regions * kHole / kPage)) * kPage;
        auto r = store->try_preadv2(buf.iovec(), buf.iovcnt(), off, 0);
        if (r.refill_size == 0 && r.size == (ssize_t)kPage) {
          hits.fetch_add(1);
          if (!check(buf, off)) break;
        }
      }
    };
    // Punch random 64K holes and refill them so reads keep hitting pages being holed out.
    auto evictor = [&](uint32_t seed) {
      std::mt19937 rng(seed);
      IOVector refill(*cacheAllocator);
      refill.push_back(kHole);
      for (int i = 0; i < kEvicts / evictors && !stop; i++) {
        off_t off = (off_t)(rng() % regions) * kHole;
        for (auto& iov : refill)
          for (size_t k = 0; k < iov.iov_len; k++)
            ((uint8_t*)iov.iov_base)[k] = byte_at(off + k);
        auto ret = store->evict(off, kHole);
        if (ret != 0) {
          int err = errno;
          ADD_FAILURE() << "Hole punch failed: offset=" << off << ", length=" << kHole
                        << ", ret=" << ret << ", errno=" << err;
          break;
        }
        auto written = store->do_pwritev2(refill.iovec(), refill.iovcnt(), off, 0);
        if (written != (ssize_t)kHole) {
          int err = errno;
          ::testing::Message detail;
          detail << "Cache refill failed: offset=" << off << ", expected bytes=" << kHole
                 << ", ret=" << written;
          if (written < 0) detail << ", errno=" << err;
          ADD_FAILURE() << detail;
          break;
        }
      }
      evictorsDone.fetch_add(1);
    };
    for (int i = 0; i < kReaders; i++) threads.emplace_back(reader, 0x9e3779b9u * (i + 1));
    for (int i = 0; i < evictors; i++) threads.emplace_back(evictor, 0x51ed270bu * (i + 1));
    while (evictorsDone.load() < evictors) photon::thread_usleep(1000);
  }

  EXPECT_GT(hits.load(), 0U);
}

TEST(CachePool, read_hit_during_evict_keeps_data) {
  readHitDuringEvict(false, 1, 64);
}

// tmpfs has no fiemap, so this exercises the in-memory filled range tracking.
TEST(CachePool, read_hit_during_evict_keeps_data_tmpfs) {
  readHitDuringEvict(true, 1, 64);
}

// Several evictors hammering one region: a write's filled range must be recorded before
// another evictor can punch the same range, or the hole ends up marked as filled.
TEST(CachePool, read_hit_during_evict_keeps_data_multi_evictor) {
  readHitDuringEvict(false, 3, 1);
}

// Populate `root` with `fileNum` cached files (one page each) through a
// throwaway cache pool, then tear that pool down leaving the files on disk.
// The returned totalUsed_ (blocks) lets callers assert the reused index.
// With `subdirs` > 0, file i goes to "/d_<i % subdirs>/f_<i>" instead.
static int64_t PopulateCacheDir(const std::string& root, int fileNum,
                                IOAlloc* allocator, int subdirs = 0) {
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, allocator, 0, nullptr, 1000);
  auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
  EXPECT_NE(nullptr, pool);
  EXPECT_TRUE(WaitScanDone(pool));  // empty dir: finishes immediately

  IOVector buffer(*allocator);
  buffer.push_back(4 * 1024);
  for (int i = 0; i < fileNum; i++) {
    std::string name = "/f_" + std::to_string(i);
    if (subdirs > 0) name = "/d_" + std::to_string(i % subdirs) + name;
    auto store = pool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
    EXPECT_NE(nullptr, store);
    if (store) {
      store->set_actual_size(4 * 1024);
      store->do_pwritev2(buffer.iovec(), buffer.iovcnt(), 0, 0);
      store->release();
    }
  }
  int64_t used = FileCachePoolTest::total_used(pool);
  delete roCachedFs;  // leaves the media files on disk for reuse
  return used;
}

// Reuse an existing cache dir: Init() must return without blocking on the
// per-file stat scan, and the background scan must rebuild the full index.
TEST(CachePool, reuse_async_scan_rebuilds_index) {
  std::string root = "ease/cache/reuse_async_scan/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);

  const int fileNum = 500;
  int64_t expectedUsed = PopulateCacheDir(root, fileNum, cacheAllocator);
  ASSERT_GT(expectedUsed, 0);

  // Reuse the same dir.
  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000,
      /*asyncInit=*/true);
  auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
  ASSERT_NE(nullptr, pool);
  DEFER(delete roCachedFs);

  ASSERT_TRUE(WaitScanDone(pool));
  using T = FileCachePoolTest;
  // Every populated file is indexed exactly once, accounting matches.
  size_t entries = T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool);
  EXPECT_EQ((size_t)fileNum, entries);
  EXPECT_EQ(expectedUsed, T::total_used(pool));
  for (int i = 0; i < fileNum; i++) {
    std::string name = "/f_" + std::to_string(i);
    EXPECT_TRUE(T::active(pool, name) || T::inactive(pool, name) || T::idle(pool, name));
  }
}

// Files spread over several top-level sub-directories, scanned serially
// (scanWorkers=0, the default) and in parallel (with fewer threads than
// requested when there are fewer sub-directories). Every file must be indexed
// exactly once and accounted for.
TEST(CachePool, reuse_async_scan_subdirs) {
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);

  const int fileNum = 600;
  struct Case { int subdirs; uint32_t workers; };
  for (auto c : {Case{3, 0}, Case{12, 0}, Case{3, 8}, Case{12, 8}}) {
    int subdirs = c.subdirs;
    std::string root = "ease/cache/reuse_async_subdirs" +
                       std::to_string(subdirs) + "_" +
                       std::to_string(c.workers) + "/";
    SetupTestDir(root);
    int64_t expectedUsed = PopulateCacheDir(root, fileNum, cacheAllocator, subdirs);
    ASSERT_GT(expectedUsed, 0);

    auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
    auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
    auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
        1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr,
        1000, /*asyncInit=*/true, c.workers);
    auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
    ASSERT_NE(nullptr, pool);
    DEFER(delete roCachedFs);

    ASSERT_TRUE(WaitScanDone(pool));
    using T = FileCachePoolTest;
    size_t entries = T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool);
    EXPECT_EQ((size_t)fileNum, entries);
    EXPECT_EQ(expectedUsed, T::total_used(pool));
    for (int i = 0; i < fileNum; i++) {
      std::string name = "/d_" + std::to_string(i % subdirs) + "/f_" + std::to_string(i);
      EXPECT_TRUE(T::active(pool, name) || T::inactive(pool, name) || T::idle(pool, name));
    }
  }
}

// The background scan races with do_open() over multiple vCPUs on the same
// files. Dedup in insertFile() must prevent double-counting / leaked lru_
// nodes: each file ends up indexed exactly once.
TEST(CachePool, reuse_scan_concurrent_open_no_double_count) {
  std::string root = "ease/cache/reuse_concurrent_open/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);

  const int fileNum = 800;
  int64_t expectedUsed = PopulateCacheDir(root, fileNum, cacheAllocator);
  ASSERT_GT(expectedUsed, 0);

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  // asyncInit=true: this test exercises the scan racing do_open() across vCPUs.
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr,
      10'000'000, /*asyncInit=*/true);
  auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
  ASSERT_NE(nullptr, pool);
  DEFER(delete roCachedFs);

  // Hammer open() across vCPUs while the scan is still populating the index.
  const int kVcpus = 4;
  const int kThreads = 8;
  ASSERT_EQ(0, photon_std::work_pool_init(kVcpus, photon::INIT_EVENT_DEFAULT,
                                          photon::INIT_IO_NONE));
  DEFER(photon_std::work_pool_fini());

  std::atomic<int> open_failures{0};
  auto worker = [&](int tid) {
    for (int i = 0; i < fileNum; i++) {
      std::string name = "/f_" + std::to_string(i);
      auto store = pool->open(name.c_str(), O_CREAT | O_RDWR, 0644);
      if (!store) { open_failures.fetch_add(1); continue; }
      store->release();
    }
  };
  std::vector<photon_std::thread> threads;
  for (int i = 0; i < kThreads; i++) threads.emplace_back(worker, i);
  for (auto& t : threads) t.join();

  ASSERT_TRUE(WaitScanDone(pool));
  pool->forceRecycle();  // quiesce

  using T = FileCachePoolTest;
  EXPECT_EQ(0, open_failures.load());
  // No duplicates: total tracked entries never exceeds the real file count.
  size_t entries = T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool);
  EXPECT_EQ((size_t)fileNum, entries);
  EXPECT_GE(T::total_used(pool), 0);
}

// Destroying the pool while the background scan is still running must join the
// scan thread cleanly (no crash / use-after-free / hang).
TEST(CachePool, reuse_destruct_during_scan) {
  std::string root = "ease/cache/reuse_destruct/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);

  const int fileNum = 2000;  // large enough that the scan is still in flight
  ASSERT_GT(PopulateCacheDir(root, fileNum, cacheAllocator), 0);

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0, nullptr, 1000,
      /*asyncInit=*/true);
  auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
  ASSERT_NE(nullptr, pool);
  // Let the scan start and process some files (yields to the scan thread), but
  // do NOT wait for it to finish, so the dtor joins a scan still in flight.
  photon::thread_usleep(2000);
  delete roCachedFs;  // must not crash or hang
}

// Default (asyncInit omitted): Init() must scan synchronously, so the moment it
// returns the index is fully rebuilt -- scan_done() is already true WITHOUT any
// waiting, and every populated file is accounted for.
TEST(CachePool, reuse_sync_scan_is_default) {
  std::string root = "ease/cache/reuse_sync_default/";
  SetupTestDir(root);
  auto cacheAllocator = new AlignedAlloc(4 * 1024);
  DEFER(delete cacheAllocator);

  const int fileNum = 800;
  int64_t expectedUsed = PopulateCacheDir(root, fileNum, cacheAllocator);
  ASSERT_GT(expectedUsed, 0);

  auto mediaFs = new_localfs_adaptor(root.c_str(), ioengine_psync);
  auto alignFs = new_aligned_fs_adaptor(mediaFs, 4 * 1024, true, true);
  // No asyncInit argument -> defaults to synchronous.
  auto roCachedFs = new_full_file_cached_fs(nullptr, alignFs, 1024 * 1024,
      1, 1000 * 1000 * 1, 128ull * 1024 * 1024, cacheAllocator, 0);
  auto pool = dynamic_cast<FileCachePool*>(roCachedFs->get_pool());
  ASSERT_NE(nullptr, pool);
  DEFER(delete roCachedFs);

  using T = FileCachePoolTest;
  // Already done at Init() return -- no WaitScanDone() needed.
  EXPECT_TRUE(T::scan_done(pool));
  size_t entries = T::active_size(pool) + T::inactive_size(pool) + T::idle_size(pool);
  EXPECT_EQ((size_t)fileNum, entries);
  EXPECT_EQ(expectedUsed, T::total_used(pool));
}

}
}
int main(int argc, char** argv) {
  log_output_level = ALOG_ERROR;

  // chdir into the base working directory once; every test root below is a
  // path relative to it (only /dev/shm paths stay absolute).
  const char* baseDir = "/mnt/tmp";
  if (::chdir(baseDir) != 0) {
    fprintf(stderr, "failed to chdir to %s: %s\n", baseDir, strerror(errno));
    return 1;
  }

  // photon::vcpu_init();
  ::testing::InitGoogleTest(&argc, argv);
  srand(time(nullptr));

  photon::init();
  DEFER(photon::fini());

  auto ret = RUN_ALL_TESTS();

  // photon::vcpu_fini();

  return ret;
}
