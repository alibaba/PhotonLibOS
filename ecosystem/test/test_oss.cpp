#include <gflags/gflags.h>
#include "../../test/gtest.h"
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/checksum/crc64ecma.h>
#include <photon/common/estring.h>
#include <photon/common/stream.h>
#include <photon/photon.h>
#include <photon/thread/thread.h>
#include <photon/net/http/server.h>
#include <photon/net/socket.h>
#include <map>

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <string>
#include <random>
#include <algorithm>

#include "../oss.h"

DEFINE_string(ak, "", "OSS Access Key ID");
DEFINE_string(sk, "", "OSS Access Key Secret");
DEFINE_string(endpoint, "", "OSS Endpoint");
DEFINE_string(bucket, "", "OSS Bucket Name");
DEFINE_string(region, "", "OSS Region");
DEFINE_bool(path_style, false, "Use path-style requests");

using namespace photon::objstore;

class BasicAuthOssTest : public ::testing::Test {
 protected:
  Client* client = nullptr;
  virtual void CreateOssClient(const ClientOptions& opts) {
    auto auth = new_basic_oss_authenticator({FLAGS_ak, FLAGS_sk, ""});
    client = new_oss_client(opts, auth);
    ASSERT_NE(client, nullptr) << "Failed to create OSS client";
  }
  void SetUp() override {
    auto random_suffix =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    bucket_prefix_ = "test_prefix_" + std::to_string(random_suffix) + "/";

    ClientOptions opts_;
    opts_.bucket = FLAGS_bucket;
    opts_.endpoint = FLAGS_endpoint;
    opts_.max_list_ret_cnt = 2;
    opts_.path_style = FLAGS_path_style;

    // v4 signature with non-empty region, otherwise v1 signature.
    opts_.region = FLAGS_region;

    if (random_suffix % 2) {
      opts_.custom_headers = {{"x-custom-trace-id", "test-run-" + std::to_string(random_suffix)},
                              {"x-oss-custom-client", "photon-test"}};
    }

    CreateOssClient(opts_);
  }

  void TearDown() override {
    if (client && !bucket_prefix_.empty()) {
      std::vector<std::string> objects;
      auto cb = [&](const ListObjectsCBParameters& cb) {
        objects.emplace_back(std::string(cb.key));
        return 0;
      };
      int ret = client->list_objects(bucket_prefix_, cb);
      ASSERT_EQ(ret, 0);

      if (objects.size()) {
        if (rand() % 2) {
          client->delete_objects(
              std::vector<std::string_view>(objects.begin(), objects.end()));
        } else {
          for (auto& obj : objects) {
            ret = client->delete_object(obj);
            ASSERT_EQ(ret, 0);
          }
        }
        objects.clear();
        ret = client->list_objects(bucket_prefix_, cb);
        ASSERT_EQ(ret, 0);
        ASSERT_EQ(objects.size(), 0);
      }
    }
    if (client) delete client;
  }

  estring get_real_test_path(std::string_view suffix) {
    estring path;
    if (suffix.size() && suffix.front() == '/') suffix.remove_prefix(1);
    path.appends(bucket_prefix_, suffix);
    return path;
  }

  void list_objects();
  void put_and_get_meta();
  void bucket_operations();
  void copy_and_rename();
  void append_and_get();
  void get_with_if_match();
  void multipart();
  void symlink();
  void batch_get_objects();
  void get_object_ranges();
  void upload_with_options();
  void fd_get_and_put();
  void fd_multipart();
  void retry_get_and_put();
  void buf_put_and_get();
  void buf_multipart();
  void request_trace();

 private:
  std::string bucket_prefix_;
};

class CachedAuthOssTest : public BasicAuthOssTest {
 protected:
  void CreateOssClient(const ClientOptions& opts) override {
    auto auth = new_basic_oss_authenticator({FLAGS_ak, FLAGS_sk, ""});
    auth = new_cached_oss_authenticator(auth, 3 /*ttl*/);
    client = new_oss_client(opts, auth);
    ASSERT_NE(client, nullptr) << "Failed to create OSS client";
  }

  void repeatedly_get();
};

class RandInvalidateCacheAuthenticator : public Authenticator {
  Authenticator* auth_ = nullptr;

 public:
  RandInvalidateCacheAuthenticator(Authenticator* auth) : auth_(auth) {}
  ~RandInvalidateCacheAuthenticator() { delete auth_; }
  virtual int sign(photon::net::http::Headers& headers,
                   const SignParameters& params) override {
    auto new_params = params;
    new_params.invalidate_cache = rand() % 2;
    return auth_->sign(headers, new_params);
  }

  virtual void set_credentials(CredentialParameters&& credentials) override {
    auth_->set_credentials(std::move(credentials));
  }
};

class CustomCachedAuthOssTest : public CachedAuthOssTest {
 protected:
  void CreateOssClient(const ClientOptions& opts) override {
    auto auth = new_basic_oss_authenticator({FLAGS_ak, FLAGS_sk, ""});
    auth = new_cached_oss_authenticator(auth, 3 /*ttl*/);
    client = new_oss_client(opts, new RandInvalidateCacheAuthenticator(auth));
    ASSERT_NE(client, nullptr) << "Failed to create OSS client";
  }
};

void BasicAuthOssTest::bucket_operations() {
  auto suffix =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  estring bucket_name;
  bucket_name.appends("photon-test-", suffix);

  ClientOptions opts;
  opts.bucket = bucket_name;
  opts.endpoint = FLAGS_endpoint;
  opts.region = FLAGS_region;
  opts.path_style = FLAGS_path_style;
  auto auth = new_basic_oss_authenticator({FLAGS_ak, FLAGS_sk, ""});
  Client* bclient = new_oss_client(opts, auth);
  ASSERT_NE(bclient, nullptr);
  DEFER(delete bclient);
  // best-effort cleanup in case an assertion fails mid-test
  DEFER({
    bclient->delete_object("bucket_operations/testfile");
    bclient->delete_bucket();
  });

  int ret = bclient->put_bucket();
  ASSERT_EQ(ret, 0);

  // the new bucket is usable right away
  char buf[3] = {1};
  iovec iov{buf, 3};
  auto crc64 = crc64ecma(buf, 3, 0);
  ret = bclient->put_object("bucket_operations/testfile", &iov, 1, &crc64);
  ASSERT_EQ(ret, 3);

  // deleting a non-empty bucket must fail
  ret = bclient->delete_bucket();
  ASSERT_EQ(ret, -1);

  ret = bclient->delete_object("bucket_operations/testfile");
  ASSERT_EQ(ret, 0);

  ret = bclient->delete_bucket();
  ASSERT_EQ(ret, 0);

  // a put right after delete_bucket returns may still succeed briefly;
  // poll until the bucket is really gone (list fails with ENOENT)
  auto no_op_cb = [](const ListObjectsCBParameters&) { return 0; };
  for (int i = 0; i < 20; i++) {
    ret = bclient->list_objects("", no_op_cb);
    if (ret == -1 && errno == ENOENT) break;
    photon::thread_usleep(100 * 1000);
  }
  ASSERT_EQ(ret, -1);
  ASSERT_EQ(errno, ENOENT);

  // the bucket is gone now
  ret = bclient->put_object("bucket_operations/testfile", &iov, 1);
  ASSERT_EQ(ret, -1);
}

void BasicAuthOssTest::list_objects() {
  std::vector<std::string> test_objects = {
      // they are in lexicographic order
      get_real_test_path("list-test/obj1.txt"),
      get_real_test_path("list-test/obj2.txt"),
      get_real_test_path("list-test/obj3.txt"),
      get_real_test_path("list-test/obj4.txt"),
      get_real_test_path("list-test/obj5.txt"),
      get_real_test_path("list-test/ocomprefix/obj6.txt")};
  auto com_prefix_key = get_real_test_path("list-test/ocomprefix/");

  char buf[3] = {3};
  iovec iov{buf, 3};
  auto crc64 = crc64ecma(buf, 3, 0);
  for (const auto& key : test_objects) {
    int ret = client->put_object(key, &iov, 1, &crc64);
    ASSERT_EQ(ret, 3);
  }

  struct ListObjectsInfo {
    estring key;
    estring etag;
    size_t size;
    time_t mtime;
    bool is_com_prefix;
    ListObjectsInfo(estring_view k, estring_view e, size_t s, time_t m,
                    bool is_com)
        : key(k), etag(e), size(s), mtime(m), is_com_prefix(is_com) {}
  };
  std::vector<ListObjectsInfo> listed_objects;
  auto list_callback = [&](const ListObjectsCBParameters& params) {
    listed_objects.emplace_back(params.key, params.etag, params.size,
                                params.mtime, params.is_com_prefix);
    return 0;
  };

  auto test_list_func = [&](auto list_fun) {
    listed_objects.clear();
    int ret =
        list_fun(get_real_test_path("list-test/"), list_callback, false, 2);
    ASSERT_EQ(ret, 0);
    ASSERT_EQ(listed_objects.size(), test_objects.size());

    for (size_t i = 0; i < listed_objects.size(); ++i) {
      EXPECT_EQ(listed_objects[i].key, test_objects[i]);
      EXPECT_FALSE(listed_objects[i].etag.empty());
      EXPECT_FALSE(listed_objects[i].is_com_prefix);
      EXPECT_EQ(listed_objects[i].size, 3);
      EXPECT_NE(listed_objects[i].mtime, 0);
    }

    listed_objects.clear();
    ret = list_fun(get_real_test_path("list-test/"), list_callback, true, 2);
    ASSERT_EQ(ret, 0);
    ASSERT_EQ(listed_objects.size(), test_objects.size());

    for (size_t i = 0; i < listed_objects.size() - 1; ++i) {
      EXPECT_EQ(listed_objects[i].key, test_objects[i]);
      EXPECT_FALSE(listed_objects[i].etag.empty());
      EXPECT_FALSE(listed_objects[i].is_com_prefix);
      EXPECT_EQ(listed_objects[i].size, 3);
      EXPECT_NE(listed_objects[i].mtime, 0);
    }

    EXPECT_TRUE(listed_objects.back().is_com_prefix);
    EXPECT_EQ(listed_objects.back().key, com_prefix_key);
  };

  test_list_func([&](std::string_view prefix, ListObjectsCallback cb,
                     bool delimiter, int max_keys) {
    ListObjectsParameters params;
    params.slash_delimiter = delimiter;
    params.max_keys = max_keys;
    params.ver = 2;
    return client->list_objects(prefix, cb, params);
  });
  test_list_func([&](std::string_view prefix, ListObjectsCallback cb,
                     bool delimiter, int max_keys) {
    ListObjectsParameters params;
    params.slash_delimiter = delimiter;
    params.max_keys = max_keys;
    params.ver = 1;
    return client->list_objects(prefix, cb, params);
  });

  auto test_one_shot = [&](auto list_fun) {
    listed_objects.clear();
    std::string marker;
    int ret = list_fun(get_real_test_path("list-test/"), list_callback, false,
                       2, &marker);
    ASSERT_EQ(ret, 0);
    ASSERT_EQ(listed_objects.size(), 2);

    ret = list_fun(get_real_test_path("list-test/"), list_callback, false, 2,
                   &marker);
    ASSERT_EQ(ret, 0);
    ASSERT_EQ(listed_objects.size(), 4);

    for (size_t i = 0; i < listed_objects.size(); ++i) {
      EXPECT_EQ(listed_objects[i].key, test_objects[i]);
    }
  };
  test_one_shot([&](std::string_view prefix, ListObjectsCallback cb,
                    bool delimiter, int max_keys, std::string* marker) {
    ListObjectsParameters params;
    params.slash_delimiter = delimiter;
    params.max_keys = max_keys;
    params.ver = 1;
    return client->list_objects(prefix, cb, params, marker);
  });
  test_one_shot([&](std::string_view prefix, ListObjectsCallback cb,
                    bool delimiter, int max_keys, std::string* marker) {
    ListObjectsParameters params;
    params.slash_delimiter = delimiter;
    params.max_keys = max_keys;
    params.ver = 2;
    return client->list_objects(prefix, cb, params, marker);
  });
}

void BasicAuthOssTest::put_and_get_meta() {
  auto path = get_real_test_path("object_meta/testfile.unknown_suffix");
  const size_t file_size = 1025;
  char buf[file_size] = {3};
  auto crc64 = crc64ecma(buf, file_size, 0);
  iovec iov{buf, file_size};
  int ret = client->put_object(path, &iov, 1, &crc64);
  ASSERT_EQ(ret, file_size) << "Failed to upload object for metadata test";
  crc64 += 1;
  ret = client->put_object(path, &iov, 1, &crc64);
  ASSERT_EQ(ret, -1) << "crc64 check did not work";

  // todo: add crc64 comparison
  ObjectHeaderMeta hmeta;
  ret = client->head_object(path, hmeta);
  ASSERT_EQ(ret, 0);
  EXPECT_TRUE(hmeta.has_etag());
  EXPECT_TRUE(hmeta.has_size());
  EXPECT_TRUE(hmeta.has_mtime());
  EXPECT_TRUE(hmeta.has_crc64());
  EXPECT_TRUE(hmeta.has_storage_class());
  EXPECT_TRUE(hmeta.has_type());
  EXPECT_EQ(hmeta.size, file_size);
  EXPECT_TRUE(!hmeta.etag.empty());
  EXPECT_NE(hmeta.mtime, 0);
  EXPECT_TRUE(hmeta.has_crc64());
  EXPECT_TRUE(!hmeta.storage_class.empty());
  EXPECT_TRUE(!hmeta.type.empty());

  ObjectMeta meta;
  ret = client->get_object_meta(path, meta);
  ASSERT_EQ(ret, 0);
  EXPECT_TRUE(meta.has_etag());
  EXPECT_TRUE(meta.has_size());
  EXPECT_TRUE(meta.has_mtime());
  EXPECT_EQ(meta.size, file_size);
  EXPECT_TRUE(!meta.etag.empty());
  EXPECT_EQ(meta.mtime, hmeta.mtime);

  ObjectHeaderMeta hmeta2;
  char buf2[2];
  iovec iov2{buf2, 2};
  ret = client->get_object_range(path, &iov2, 1, file_size - 1, &hmeta2);
  ASSERT_EQ(ret, 1);
  /// From testing, get obj range will return all the following fileds.
  EXPECT_EQ(hmeta2.flags, hmeta.flags);
  EXPECT_EQ(hmeta2.size, hmeta.size);
  EXPECT_EQ(hmeta2.crc64, hmeta.crc64);
  EXPECT_EQ(hmeta2.mtime, hmeta.mtime);
  EXPECT_EQ(hmeta2.storage_class, hmeta.storage_class);
  EXPECT_EQ(hmeta2.crc64, hmeta.crc64);
  EXPECT_EQ(hmeta2.etag, hmeta.etag);

  auto expected_crc64 = hmeta2.crc64;
  ret = client->put_object(path, &iov, 1, &expected_crc64);
  ASSERT_EQ(ret, file_size);
  expected_crc64 = hmeta2.crc64 + 1;
  ret = client->put_object(path, &iov, 1, &expected_crc64);
  ASSERT_EQ(ret, -1);
}

void BasicAuthOssTest::copy_and_rename() {
  auto src = get_real_test_path("copy_and_rename_object/src.mp3");
  auto dst = get_real_test_path("copy_and_rename_object/dst.mp4");

  iovec iov{nullptr, 0};
  int ret = client->put_object(src, &iov, 1);
  ASSERT_EQ(ret, 0);
  ret = client->copy_object(src, dst, false, true);
  ASSERT_EQ(ret, 0);
  ret = client->copy_object(src, dst, false, true);
  ASSERT_EQ(ret, -1);  // overwrite is not allowed

  auto dst2 = get_real_test_path("copy_and_rename_object/dst2.mp4");
  ObjectCopyOptions copy_opts;
  copy_opts.overwrite = true;
  copy_opts.set_mime = true;
  ret = client->copy_object(dst, dst2, copy_opts);
  ASSERT_EQ(ret, 0);
  EXPECT_TRUE(copy_opts.crc64.has_value());

  ret = client->rename_object(src, dst);
  ASSERT_EQ(ret, 0);
}

void BasicAuthOssTest::append_and_get() {
  auto path = get_real_test_path("append_and_get/testfile");

  char buf[2] = {'1', '2'};
  iovec iov{buf, 2};
  int ret = client->append_object(path, &iov, 1, 0);
  ASSERT_EQ(ret, 2);
  ret = client->append_object(path, &iov, 1, 2);
  ASSERT_EQ(ret, 2);

  char buf2[4];
  iovec iov2{buf2, 4};
  ret = client->get_object_range(path, &iov2, 1, 0);
  ASSERT_EQ(ret, 4);
  ASSERT_EQ(std::string(buf2, 4), "1212");
}

void BasicAuthOssTest::get_with_if_match() {
  auto path = get_real_test_path("get_if_match/object");
  const std::string data = "hello if-match";
  const std::string stale_etag = "\"00000000000000000000000000000000\"";
  iovec iov{(void*)data.data(), data.size()};
  ASSERT_EQ(client->put_object(path, &iov, 1), (ssize_t)data.size());

  ObjectHeaderMeta hmeta;
  ASSERT_EQ(client->head_object(path, hmeta), 0);
  ASSERT_TRUE(hmeta.has_etag());

  // iov path: a matching meta->etag is sent as If-Match and the data returns.
  char buf[6] = {};
  iovec riov[] = {{buf, 2}, {buf + 2, sizeof(buf) - 2}};
  ObjectHeaderMeta meta;
  meta.set_etag(hmeta.etag);
  RequestTrace trace;
  auto ret = client->get_object_range(path, riov, 2, 2, &meta, &trace);
  ASSERT_EQ(ret, (ssize_t)sizeof(buf));
  EXPECT_EQ(std::string(buf, sizeof(buf)), data.substr(2, sizeof(buf)));
  EXPECT_EQ(meta.etag, hmeta.etag);
  EXPECT_EQ(trace.http_code, 206);
  EXPECT_EQ(trace.attempts, 1u);

  // Mismatching etag: ESTALE, no body transferred, buffer untouched.
  std::memset(buf, '?', sizeof(buf));
  meta.set_etag(stale_etag);
  trace.reset();
  ret = client->get_object_range(path, riov, 2, 2, &meta, &trace);
  int saved_errno = errno;
  EXPECT_EQ(ret, -1);
  EXPECT_EQ(saved_errno, ESTALE);
  EXPECT_EQ(std::string(buf, sizeof(buf)), std::string(sizeof(buf), '?'));
  EXPECT_EQ(trace.http_code, 412);
  EXPECT_EQ(trace.attempts, 1u);

  // Custom BodyReader with a matching etag.
  char reader_buf[4] = {};
  ObjectHeaderMeta rmeta;
  rmeta.set_etag(hmeta.etag);
  bool reader_called = false;
  trace.reset();
  ret = client->get_object_range(path, 1, sizeof(reader_buf),
      [&](IStream* input) -> ssize_t {
        reader_called = true;
        return input->read(reader_buf, sizeof(reader_buf));
      }, &rmeta, &trace);
  ASSERT_EQ(ret, (ssize_t)sizeof(reader_buf));
  EXPECT_TRUE(reader_called);
  EXPECT_EQ(std::string(reader_buf, sizeof(reader_buf)),
            data.substr(1, sizeof(reader_buf)));
  EXPECT_EQ(rmeta.etag, hmeta.etag);
  EXPECT_EQ(trace.http_code, 206);
  EXPECT_EQ(trace.attempts, 1u);

  // Custom BodyReader with a mismatching etag: reader is never invoked.
  std::memset(reader_buf, '?', sizeof(reader_buf));
  rmeta.set_etag(stale_etag);
  reader_called = false;
  trace.reset();
  ret = client->get_object_range(path, 1, sizeof(reader_buf),
      [&](IStream* input) -> ssize_t {
        reader_called = true;
        return input->read(reader_buf, sizeof(reader_buf));
      }, &rmeta, &trace);
  saved_errno = errno;
  EXPECT_EQ(ret, -1);
  EXPECT_EQ(saved_errno, ESTALE);
  EXPECT_FALSE(reader_called);
  EXPECT_EQ(std::string(reader_buf, sizeof(reader_buf)),
            std::string(sizeof(reader_buf), '?'));
  EXPECT_EQ(trace.http_code, 412);
  EXPECT_EQ(trace.attempts, 1u);

  // No etag set: unconditional read returns the data.
  char ubuf[6] = {};
  iovec uiov{ubuf, sizeof(ubuf)};
  ObjectHeaderMeta umeta;
  ASSERT_EQ(client->get_object_range(path, &uiov, 1, 2, &umeta),
            (ssize_t)sizeof(ubuf));
  EXPECT_EQ(std::string(ubuf, sizeof(ubuf)), data.substr(2, sizeof(ubuf)));

  // Zero-length read: no request is sent and the reader is not invoked.
  reader_called = false;
  trace.reset();
  ret = client->get_object_range(path, 0, 0,
      [&](IStream*) -> ssize_t {
        reader_called = true;
        return 0;
      }, nullptr, &trace);
  EXPECT_EQ(ret, 0);
  EXPECT_FALSE(reader_called);
  EXPECT_EQ(trace.attempts, 0u);
}

void BasicAuthOssTest::multipart() {
  auto path = get_real_test_path("multipart_upload/testfile");

  void* context = nullptr;
  int ret = client->init_multipart_upload(path, &context);
  ASSERT_EQ(ret, 0);
  const size_t buf_size = 1048577;
  uint64_t crc64 = 0;
  for (int i = 0; i < 5; i++) {
    char buf[buf_size] = {(char)i};
    crc64 = crc64ecma(buf, buf_size, crc64);
    iovec iov{buf, buf_size};

    auto part_crc64 = crc64ecma(buf, buf_size, 0);
    ret = client->upload_part(context, &iov, 1, i + 1, &part_crc64);
    ASSERT_EQ(ret, buf_size);
  }
  ret = client->complete_multipart_upload(context, &crc64);
  ASSERT_EQ(ret, 0);

  ObjectMeta meta;
  ret = client->get_object_meta(path, meta);
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(meta.size, buf_size * 5);

  auto path4copy = get_real_test_path("multipart_upload/testfile_copy");
  auto ctx = client->init_multipart_upload(path4copy);
  if (!ctx) {
    ASSERT_TRUE(false);
  }
  for (int i = 0; i < 5; i++) {
    ObjectPartCopyOptions pc_opts;
    ret = ctx.copy(i * buf_size, buf_size, i + 1, path, pc_opts);
    ASSERT_EQ(ret, 0);
    EXPECT_TRUE(pc_opts.crc64.has_value());
  }
  ret = ctx.complete(nullptr);
  ASSERT_EQ(ret, 0);

  ObjectMeta meta_copyed;
  ret = client->get_object_meta(path4copy, meta_copyed);
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(meta.size, meta_copyed.size);
  EXPECT_EQ(meta.etag, meta_copyed.etag);

  auto path4abort = get_real_test_path("multipart_upload/testfile_abort");
  ctx = client->init_multipart_upload(path4abort);
  if (!ctx) {
    ASSERT_TRUE(false);
  }
  for (int i = 0; i < 5; i++) {
    ret = ctx.copy(i * buf_size, buf_size, i + 1, path);
    ASSERT_EQ(ret, 0);
  }
  ret = ctx.abort();
  ASSERT_EQ(ret, 0);
}

void BasicAuthOssTest::symlink() {
  auto src = get_real_test_path("symlink/source");
  auto target = "symlink/target";

  int r = client->put_symlink(src, target);
  ASSERT_EQ(r, 0);

  std::string oss_target;
  r = client->get_symlink(src, oss_target);
  ASSERT_EQ(r, 0);

  EXPECT_EQ(oss_target, target);

  std::vector<std::string> objects;
  auto cb = [&](const ListObjectsCBParameters& cb) {
    objects.emplace_back(cb.key);
    if (cb.type == "Symlink") return 0;
    return -1;
  };
  int ret = client->list_objects(get_real_test_path("symlink/"), cb);
  EXPECT_EQ(ret, 0);
  ASSERT_EQ(objects.size(), 1);
  EXPECT_EQ(objects[0], src);
}

void BasicAuthOssTest::batch_get_objects() {
  int good_obj_cnt = 6, bad_obj_cnt = 3;
  std::vector<std::string> good_objs;
  std::vector<std::string> bad_objs;

  const size_t file_size = 1024;
  char test_data[file_size];
  for (size_t i = 0; i < file_size; i++) {
    test_data[i] = 'A' + (i % 26);
  }
  iovec iov{test_data, file_size};

  for (int i = 0; i < good_obj_cnt; i++) {
    auto src = get_real_test_path("batch_get_objects/good_testfile" +
                                  std::to_string(i));
    good_objs.push_back(src);

    auto crc64 = crc64ecma(test_data, file_size, 0);
    int ret = client->put_object(src, &iov, 1, &crc64);
    ASSERT_EQ(ret, (int)file_size) << "Failed to upload test object " << i;
  }

  for (int i = 0; i < bad_obj_cnt; i++) {
    auto src = get_real_test_path("batch_get_objects/bad_testfile" +
                                  std::to_string(i));
    bad_objs.push_back(src);
  }

  std::vector<GetObjectParameters> params_vec;
  std::vector<char*> bufs(good_objs.size());
  std::vector<struct iovec> iovs(good_objs.size());
  DEFER(for (auto buf : bufs) { delete buf; });

  for (size_t i = 0; i < good_objs.size(); i++) {
    auto buf_size = (i == 0) ? (file_size + 1) : (file_size - i);

    char* buffer = (char *)malloc(buf_size);
    bufs[i] = buffer;
    iovs[i] = {buffer, buf_size};

    GetObjectParameters params;
    params.offset = i;
    params.iov = &iovs[i];
    params.iovcnt = 1;
    params.object = good_objs[i];
    params_vec.push_back(params);
  }

  for (size_t i = 0; i < bad_objs.size(); i++) {
    GetObjectParameters params;
    params.object = bad_objs[i];
    params_vec.push_back(params);

    // no need to fill other information for bad objects
  }

  ObjectHeaderMeta hmeta;
  if (good_obj_cnt > 0) {
    params_vec[rand() % good_obj_cnt].meta = &hmeta;
  }

  std::random_device rd;
  std::mt19937 gen(rd());
  std::shuffle(params_vec.begin(), params_vec.end(), gen);

  int ret = client->batch_get_objects(params_vec);
  ASSERT_EQ(ret, good_obj_cnt);

  if (good_obj_cnt > 0) {
    EXPECT_EQ(hmeta.size, file_size);
    EXPECT_TRUE(!hmeta.etag.empty());
    EXPECT_NE(hmeta.mtime, 0);
    EXPECT_TRUE(hmeta.has_crc64());
    EXPECT_TRUE(!hmeta.storage_class.empty());
    EXPECT_TRUE(!hmeta.type.empty());
    LOG_INFO("etag ` mtime ` crc64 ` storage_class ` type `", hmeta.etag,
             hmeta.mtime, hmeta.crc64, hmeta.storage_class, hmeta.type);
  }

  for (auto& param : params_vec) {
    if (param.iov) {
      // good object 
      if (param.iov->iov_len > file_size) {
        ASSERT_EQ(param.result, file_size); // only valid data are returned
      } else {
        ASSERT_EQ(param.result, param.iov->iov_len);
      }
    }
  }

  for (size_t i = 0; i < good_objs.size(); i++) {
    bool data_correct = true;
    for (size_t j = i; j < file_size ; j++) {
      if (bufs[i][j-i] != (char)('A' + (j % 26))) {
        data_correct = false;
        LOG_INFO("Data mismatch for good object ` at offset ` ` `", i, j, (int)bufs[i][j], ('A' + (j % 26)));
        break;
      }
    }
    ASSERT_TRUE(data_correct) << "Data mismatch for good object " << i;
  }
}

void BasicAuthOssTest::get_object_ranges() {
  // range lists that OSS would not answer with one part per range are rejected
  // before anything reaches the network, so no object is needed for these
  char small[8];
  iovec small_iov{small, sizeof(small)};
  std::vector<GetRangeParameters> rejected = {{&small_iov, 1, 0}};
  ASSERT_EQ(client->get_object_ranges("unused", rejected), -1) << "single range";
  ASSERT_EQ(errno, EINVAL);
  rejected = {{&small_iov, 1, 0}, {&small_iov, 1, 4}};
  ASSERT_EQ(client->get_object_ranges("unused", rejected), -1) << "overlapping";
  ASSERT_EQ(errno, EINVAL);
  rejected = {{&small_iov, 1, 100}, {&small_iov, 1, 0}};
  ASSERT_EQ(client->get_object_ranges("unused", rejected), -1) << "descending";
  ASSERT_EQ(errno, EINVAL);
  rejected.assign(51, {&small_iov, 1, 0});  // one more than OSS accepts
  for (size_t i = 0; i < rejected.size(); i++) rejected[i].offset = i * 16;
  ASSERT_EQ(client->get_object_ranges("unused", rejected), -1) << "too many";
  ASSERT_EQ(errno, EINVAL);

  // large enough that a part outgrows the parser's framing buffer and spans
  // several reads of the body
  const size_t file_size = 1 << 20;
  std::vector<char> test_data(file_size);
  for (size_t i = 0; i < file_size; i++) test_data[i] = 'A' + (i % 26);

  auto path = get_real_test_path("get_object_ranges/testfile");
  iovec src{test_data.data(), file_size};
  auto crc64 = crc64ecma(test_data.data(), file_size, 0);
  ASSERT_EQ(client->put_object(path, &src, 1, &crc64), (ssize_t)file_size);

  // a single-range GET signs fewer x-oss-* headers than the multi-range one
  // below, and both have to survive the same signature cache
  char probe[16];
  ASSERT_EQ(client->get_object_range(path, probe, sizeof(probe), 0),
            (ssize_t)sizeof(probe));

  // ascending and non-overlapping, the middle range scattered over two buffers
  std::vector<char> b0(1000), b1(4096), b2(300000);
  iovec iov0{b0.data(), b0.size()};
  iovec iov1[2] = {{b1.data(), 2048}, {b1.data() + 2048, 2048}};
  iovec iov2{b2.data(), b2.size()};
  std::vector<GetRangeParameters> ranges = {
      {&iov0, 1, 0},
      {iov1, 2, 4096},
      {&iov2, 1, (off_t)(file_size - b2.size())}};

  ASSERT_EQ(client->get_object_ranges(path, ranges), 0);

  const std::vector<char>* bufs[] = {&b0, &b1, &b2};
  for (size_t i = 0; i < ranges.size(); i++) {
    ASSERT_EQ(ranges[i].result, (ssize_t)bufs[i]->size()) << "range " << i;
    ASSERT_EQ(memcmp(bufs[i]->data(), test_data.data() + ranges[i].offset,
                     bufs[i]->size()),
              0)
        << "range " << i;
  }

  // the parser consumed the body as far as the connection is concerned
  ASSERT_EQ(client->get_object_range(path, probe, sizeof(probe), 0),
            (ssize_t)sizeof(probe));

  // a range list reaching past the end of the object is not answered as
  // multipart at all, and is reported as a rejected range list
  std::vector<char> tail(64);
  iovec iov_tail{tail.data(), tail.size()};
  std::vector<GetRangeParameters> overshooting = {
      {&iov0, 1, 0}, {&iov_tail, 1, (off_t)(file_size - 32)}};
  ASSERT_EQ(client->get_object_ranges(path, overshooting), -1);
  ASSERT_EQ(errno, EINVAL);
}

void BasicAuthOssTest::upload_with_options() {
  // put_object
  auto path = get_real_test_path("upload_with_options/testfile");
  const size_t file_size = 1025;
  char buf[file_size] = {3};
  auto crc64 = crc64ecma(buf, file_size, 0);
  iovec iov{buf, file_size};

  std::string etag;
  ObjectUploadOptions opts{&crc64, &etag};
  int ret = client->put_object(path, &iov, 1, opts);
  ASSERT_EQ(ret, file_size) << "Failed to put object for upload test";

  uint64_t invalid_crc64 = 0xdeadbeef;
  ObjectUploadOptions opts_wrong_crc64{&invalid_crc64, &etag};
  ret = client->put_object(path, &iov, 1, opts_wrong_crc64);
  ASSERT_EQ(ret, -1) << "crc64 check did not work";

  ObjectMeta meta;
  ret = client->get_object_meta(path, meta);
  ASSERT_EQ(ret, 0);
  EXPECT_TRUE(meta.has_etag());
  EXPECT_EQ(meta.etag, etag);

  // append_object
  path = get_real_test_path("upload_with_options/testfile.append");

  ret = client->append_object(path, &iov, 1, 0, opts);
  ASSERT_EQ(ret, file_size) << "Failed to append object for upload test";

  ret = client->get_object_meta(path, meta);
  ASSERT_EQ(ret, 0);
  EXPECT_TRUE(meta.has_etag());
  EXPECT_EQ(meta.etag, etag);

  // multipart
  path = get_real_test_path("upload_with_options/testfile.multipart");
  void* context = nullptr;
  ret = client->init_multipart_upload(path, &context);
  ASSERT_EQ(ret, 0);

  ret = client->upload_part(context, &iov, 1, 1, opts);
  ASSERT_EQ(ret, file_size) << "Failed to upload object for upload test";

  ret = client->complete_multipart_upload(context, opts);
  ASSERT_EQ(ret, 0);

  ret = client->get_object_meta(path, meta);
  ASSERT_EQ(ret, 0);
  EXPECT_TRUE(meta.has_etag());
  EXPECT_EQ(meta.etag, etag);
}

struct FdWriterCtx {
  int fd;
  off_t base_offset;
  size_t length;
  // If true, fail on the first invocation (without a complete write) to trigger
  // do_http_call's retry; later invocations write the complete body. Used to
  // verify the writer is re-invoked from the beginning on a fresh socket.
  bool fail_first = false;
  int invocations = 0;
};

struct FdReaderCtx {
  int fd;
  off_t base_offset;
  // If true, read only a small portion on the first invocation and return short
  // (total < content_length) to trigger get_object_range's retry; later
  // invocations (a fresh GET) read the complete body.
  bool short_first = false;
  int invocations = 0;
};

// Reads the complete body from the stream and pwrites it to fd, looping until
// the stream ends. With short_first set, returns a partial read once to
// exercise the retry path.
static ssize_t fd_body_reader_cb(void* ctx_ptr, IStream* input) {
  auto* ctx = static_cast<FdReaderCtx*>(ctx_ptr);
  char buf[64 * 1024];
  ++ctx->invocations;
  if (ctx->short_first && ctx->invocations == 1) {
    // deliberately read too little to force a partial read
    ssize_t n = input->read(buf, 100);
    if (n <= 0) return n;
    if (::pwrite(ctx->fd, buf, n, ctx->base_offset) != n) return -1;
    return n;
  }
  ssize_t total = 0;
  while (true) {
    ssize_t n = input->read(buf, sizeof(buf));
    if (n < 0) return n;
    if (n == 0) break;
    if (::pwrite(ctx->fd, buf, n, ctx->base_offset + total) != n) return -1;
    total += n;
  }
  return total;
}

// Reads `length` bytes from fd and writes the complete body to the stream,
// looping until done. With fail_first set, fails once to exercise the retry
// path.
static ssize_t fd_body_writer_cb(void* ctx_ptr, IStream* output) {
  auto* ctx = static_cast<FdWriterCtx*>(ctx_ptr);
  ++ctx->invocations;
  if (ctx->fail_first && ctx->invocations == 1) return -1;
  char buf[64 * 1024];
  size_t total = 0;
  while (total < ctx->length) {
    size_t want = std::min(ctx->length - total, sizeof(buf));
    ssize_t n = ::pread(ctx->fd, buf, want, ctx->base_offset + total);
    if (n <= 0) return -1;
    if (output->write(buf, n) != n) return -1;
    total += n;
  }
  return (ssize_t)total;
}

void BasicAuthOssTest::fd_get_and_put() {
  auto path = get_real_test_path("fd_get_and_put/testfile");

  // Prepare a temp file with random data
  const size_t file_size = 1024 * 100 + 7;  // 100KB + 7 bytes
  std::vector<char> data(file_size);
  std::mt19937 rng(42);
  for (auto& c : data) c = static_cast<char>(rng() & 0xFF);

  char tmpfile[] = "/tmp/photon_oss_test_put_XXXXXX";
  int fd = ::mkstemp(tmpfile);
  ASSERT_GE(fd, 0);
  DEFER(::close(fd); ::unlink(tmpfile));
  ASSERT_EQ(::pwrite(fd, data.data(), file_size, 0), (ssize_t)file_size);

  // Upload using BodyWriter from fd
  FdWriterCtx wctx{fd, 0, file_size};
  BodyWriter writer{&wctx, &fd_body_writer_cb};
  ObjectUploadOptions opts;
  auto ret = client->put_object(path, file_size, writer, opts);
  ASSERT_EQ(ret, (ssize_t)file_size) << "put_object(BodyWriter) failed";

  // Download using BodyReader to fd
  char tmpfile_dl[] = "/tmp/photon_oss_test_get_XXXXXX";
  int fd_dl = ::mkstemp(tmpfile_dl);
  ASSERT_GE(fd_dl, 0);
  DEFER(::close(fd_dl); ::unlink(tmpfile_dl));
  ASSERT_EQ(::ftruncate(fd_dl, file_size), 0);

  FdReaderCtx rctx{fd_dl, 0};
  BodyReader reader{&rctx, &fd_body_reader_cb};
  ret = client->get_object_range(path, 0, file_size, reader);
  ASSERT_EQ(ret, (ssize_t)file_size) << "get_object_range(BodyReader) failed";

  std::vector<char> downloaded(file_size);
  ASSERT_EQ(::pread(fd_dl, downloaded.data(), file_size, 0), (ssize_t)file_size);
  ASSERT_EQ(data, downloaded);

  // Verify partial range download (offset=1024, count=512) to fd
  FdReaderCtx rctx_partial{fd_dl, 0};
  BodyReader reader_partial{&rctx_partial, &fd_body_reader_cb};
  ret = client->get_object_range(path, 1024, 512, reader_partial);
  ASSERT_EQ(ret, 512);
  char partial_buf[512];
  ASSERT_EQ(::pread(fd_dl, partial_buf, 512, 0), 512);
  ASSERT_EQ(memcmp(partial_buf, data.data() + 1024, 512), 0);

  // Also verify iov-based download still works
  std::vector<char> downloaded_iov(file_size);
  struct iovec iov = {downloaded_iov.data(), file_size};
  ret = client->get_object_range(path, &iov, 1, 0);
  ASSERT_EQ(ret, (ssize_t)file_size) << "get_object_range(iov) failed";
  ASSERT_EQ(data, downloaded_iov);
}

void BasicAuthOssTest::fd_multipart() {
  auto path = get_real_test_path("fd_multipart/testfile");

  // Prepare source file with 3 parts
  const size_t part_size = 1048576 + 13;  // >1MB per part (OSS minimum)
  const int num_parts = 3;
  const size_t total_size = part_size * num_parts;

  std::vector<char> data(total_size);
  std::mt19937 rng(123);
  for (auto& c : data) c = static_cast<char>(rng() & 0xFF);

  char tmpfile[] = "/tmp/photon_oss_test_mp_XXXXXX";
  int fd = ::mkstemp(tmpfile);
  ASSERT_GE(fd, 0);
  DEFER(::close(fd); ::unlink(tmpfile));
  ASSERT_EQ(::pwrite(fd, data.data(), total_size, 0), (ssize_t)total_size);

  // Multipart upload using BodyWriter from fd
  void* context = nullptr;
  int ret = client->init_multipart_upload(path, &context);
  ASSERT_EQ(ret, 0);

  for (int i = 0; i < num_parts; i++) {
    FdWriterCtx wctx{fd, (off_t)(i * part_size), part_size};
    BodyWriter writer{&wctx, &fd_body_writer_cb};
    ObjectUploadOptions opts;
    auto r = client->upload_part(context, part_size, i + 1, writer, opts);
    ASSERT_EQ(r, (ssize_t)part_size) << "upload_part(BodyWriter) failed on part " << (i + 1);
  }

  ret = client->complete_multipart_upload(context);
  ASSERT_EQ(ret, 0);

  // Download and verify
  std::vector<char> downloaded(total_size);
  struct iovec diov = {downloaded.data(), total_size};
  auto r = client->get_object_range(path, &diov, 1, 0);
  ASSERT_EQ(r, (ssize_t)total_size);
  ASSERT_EQ(data, downloaded);
}

void BasicAuthOssTest::retry_get_and_put() {
  auto path = get_real_test_path("retry_get_and_put/testfile");

  // Use a file larger than one read chunk so the reader's first (short) read
  // is strictly less than content_length.
  const size_t file_size = 1024 * 100 + 7;  // 100KB + 7 bytes
  std::vector<char> data(file_size);
  std::mt19937 rng(7);
  for (auto& c : data) c = static_cast<char>(rng() & 0xFF);

  char tmpfile[] = "/tmp/photon_oss_test_retry_XXXXXX";
  int fd = ::mkstemp(tmpfile);
  ASSERT_GE(fd, 0);
  DEFER(::close(fd); ::unlink(tmpfile));
  ASSERT_EQ(::pwrite(fd, data.data(), file_size, 0), (ssize_t)file_size);

  // put_object: writer fails on the first attempt -> do_http_call retries,
  // re-invoking the writer from the beginning on a fresh socket.
  FdWriterCtx wctx{fd, 0, file_size, /*fail_first=*/true};
  BodyWriter writer{&wctx, &fd_body_writer_cb};
  ObjectUploadOptions opts;
  auto ret = client->put_object(path, file_size, writer, opts);
  ASSERT_EQ(ret, (ssize_t)file_size) << "put_object with retry failed";
  ASSERT_GT(wctx.invocations, 1) << "do_http_call retry did not happen for put";

  // get_object_range: reader returns short on the first attempt -> the
  // `ret != content_length` check triggers a full retry (a fresh GET).
  char tmpfile_dl[] = "/tmp/photon_oss_test_retry_dl_XXXXXX";
  int fd_dl = ::mkstemp(tmpfile_dl);
  ASSERT_GE(fd_dl, 0);
  DEFER(::close(fd_dl); ::unlink(tmpfile_dl));
  ASSERT_EQ(::ftruncate(fd_dl, file_size), 0);

  FdReaderCtx rctx{fd_dl, 0, /*short_first=*/true};
  BodyReader reader{&rctx, &fd_body_reader_cb};
  ret = client->get_object_range(path, 0, file_size, reader);
  ASSERT_EQ(ret, (ssize_t)file_size) << "get_object_range with retry failed";
  ASSERT_GT(rctx.invocations, 1) << "get_object_range retry did not happen";

  std::vector<char> downloaded(file_size);
  ASSERT_EQ(::pread(fd_dl, downloaded.data(), file_size, 0), (ssize_t)file_size);
  ASSERT_EQ(data, downloaded) << "content mismatch after retry";
}

void CachedAuthOssTest::repeatedly_get() {
  std::vector<std::string> paths;
  const size_t file_size = 1025;
  char buf[file_size] = {2};
  iovec iov{buf, file_size};
  auto crc64 = crc64ecma(buf, file_size, 0);
  for (int i = 0; i < 10; i++) {
    auto path =
        get_real_test_path("rput_and_get/testfile.suffix" + std::to_string(i));
    int ret = client->put_object(path, &iov, 1, &crc64);
    ASSERT_EQ(ret, file_size) << "Failed to upload object for metadata test";
    paths.push_back(path);
  }

  for (size_t i = 0; i < 10; i++) {
    for (size_t j = 0; j < paths.size(); j++) {
      iov.iov_len = i + 1;
      auto ret = client->get_object_range(paths[j], &iov, 1, i, nullptr);
      EXPECT_EQ(ret, i + 1);
    }
  }

  client->set_credentials({"invalid creds"});
  LOG_INFO("creds invalidated");
  iov.iov_len = 1;
  auto ret = client->get_object_range(paths[0], &iov, 1, 0, nullptr);
  EXPECT_EQ(ret, -1);
  client->set_credentials({FLAGS_ak, FLAGS_sk});
  ret = client->get_object_range(paths[0], &iov, 1, 0, nullptr);
  EXPECT_EQ(ret, 1);
}

void BasicAuthOssTest::buf_put_and_get() {
  auto path = get_real_test_path("buf_put_and_get/testfile");
  const size_t file_size = 2048;
  char write_buf[file_size];
  for (size_t i = 0; i < file_size; i++) write_buf[i] = (char)(i & 0xff);

  // put_object with buf+size
  ObjectUploadOptions opts;
  auto ret = client->put_object(path, write_buf, file_size, opts);
  ASSERT_EQ(ret, (ssize_t)file_size);

  // get_object_range with buf+size
  char read_buf[file_size] = {};
  ret = client->get_object_range(path, read_buf, file_size, 0);
  ASSERT_EQ(ret, (ssize_t)file_size);
  ASSERT_EQ(memcmp(write_buf, read_buf, file_size), 0);

  // partial range read with buf+size
  char partial_buf[128] = {};
  ret = client->get_object_range(path, partial_buf, 128, 100);
  ASSERT_EQ(ret, 128);
  ASSERT_EQ(memcmp(write_buf + 100, partial_buf, 128), 0);
}

void BasicAuthOssTest::buf_multipart() {
  auto path = get_real_test_path("buf_multipart/testfile");
  const size_t part_size = 1048576;  // 1MB, minimum part size

  void* context = nullptr;
  int ret = client->init_multipart_upload(path, &context);
  ASSERT_EQ(ret, 0);

  std::vector<char> part_buf(part_size);
  for (int i = 0; i < 3; i++) {
    ObjectUploadOptions opts;
    memset(part_buf.data(), 'A' + i, part_size);
    auto r =
        client->upload_part(context, part_buf.data(), part_size, i + 1, opts);
    ASSERT_EQ(r, (ssize_t)part_size);
  }

  ret = client->complete_multipart_upload(context);
  ASSERT_EQ(ret, 0);

  // verify by reading back
  std::vector<char> verify_buf(part_size);
  std::vector<char> expected(part_size);
  for (int i = 0; i < 3; i++) {
    auto r = client->get_object_range(path, verify_buf.data(), part_size,
                                      (off_t)i * part_size);
    ASSERT_EQ(r, (ssize_t)part_size);
    memset(expected.data(), 'A' + i, part_size);
    ASSERT_EQ(memcmp(verify_buf.data(), expected.data(), part_size), 0);
  }
}

void BasicAuthOssTest::request_trace() {
  auto path = get_real_test_path("request_trace/testfile");
  char buf[4] = {1};
  iovec iov{buf, sizeof(buf)};

  // success: the last 2xx response is reflected in the trace
  RequestTrace trace;
  int ret = client->put_object(path, &iov, 1, nullptr, &trace);
  ASSERT_EQ(ret, (ssize_t)sizeof(buf));
  EXPECT_EQ(trace.http_code, 200);
  EXPECT_TRUE(!trace.request_id.empty());
  EXPECT_GE(trace.attempts, 1);
  EXPECT_FALSE(trace.throttled);
  EXPECT_GE(trace.server_time_ms, 1);

  ObjectHeaderMeta hmeta;
  ret = client->head_object(path, hmeta, &trace);
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(trace.http_code, 200);
  EXPECT_TRUE(!trace.request_id.empty());

  // failure: a 404 still carries the server's response
  char buf2[4];
  iovec iov2{buf2, sizeof(buf2)};
  ret = client->get_object_range(get_real_test_path("request_trace/missing"),
                                 &iov2, 1, 0, nullptr, &trace);
  ASSERT_EQ(ret, -1);
  EXPECT_EQ(trace.http_code, 404);
  EXPECT_TRUE(!trace.request_id.empty());

  // reuse without reset(): `attempts` accumulates across calls
  auto attempts = trace.attempts;
  ret = client->head_object(path, hmeta, &trace);
  ASSERT_EQ(ret, 0);
  EXPECT_GE(trace.attempts, attempts + 1);

  // reuse after reset(): fields start over
  trace.reset();
  ret = client->head_object(path, hmeta, &trace);
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(trace.attempts, 1);
  EXPECT_EQ(trace.http_code, 200);

  // a multi-page listing accumulates `attempts` across pages
  for (int i = 0; i < 2; i++) {
    ret = client->put_object(
        get_real_test_path("request_trace/page" + std::to_string(i)), &iov, 1);
    ASSERT_EQ(ret, (ssize_t)sizeof(buf));
  }
  trace.reset();
  std::vector<std::string> objects;
  auto cb = [&](const ListObjectsCBParameters& cb) {
    objects.emplace_back(std::string(cb.key));
    return 0;
  };
  ret = client->list_objects(bucket_prefix_, cb, {}, nullptr, &trace);
  ASSERT_EQ(ret, 0);
  EXPECT_GE(objects.size(), 3);
  EXPECT_GE(trace.attempts, 2);
}

TEST_F(BasicAuthOssTest, list_objects) { list_objects(); }
TEST_F(BasicAuthOssTest, bucket_operations) { bucket_operations(); }
TEST_F(BasicAuthOssTest, multipart) { multipart(); }
TEST_F(BasicAuthOssTest, append_and_get) { append_and_get(); }
TEST_F(BasicAuthOssTest, get_with_if_match) { get_with_if_match(); }
TEST_F(BasicAuthOssTest, put_and_get_meta) { put_and_get_meta(); }
TEST_F(BasicAuthOssTest, copy_and_rename) { copy_and_rename(); }
TEST_F(BasicAuthOssTest, symlink) { symlink(); }
TEST_F(BasicAuthOssTest, batch_get_objects) { batch_get_objects(); }
TEST_F(BasicAuthOssTest, get_object_ranges) { get_object_ranges(); }
TEST_F(BasicAuthOssTest, request_trace) { request_trace(); }

TEST_F(BasicAuthOssTest, upload_with_options) { upload_with_options(); }
TEST_F(BasicAuthOssTest, fd_get_and_put) { fd_get_and_put(); }
TEST_F(BasicAuthOssTest, fd_multipart) { fd_multipart(); }
TEST_F(BasicAuthOssTest, retry_get_and_put) { retry_get_and_put(); }
TEST_F(BasicAuthOssTest, buf_put_and_get) { buf_put_and_get(); }
TEST_F(BasicAuthOssTest, buf_multipart) { buf_multipart(); }
TEST_F(CachedAuthOssTest, listobjects) { list_objects(); }
TEST_F(CachedAuthOssTest, multipart) { multipart(); }
TEST_F(CachedAuthOssTest, append_and_get) { append_and_get(); }
TEST_F(CachedAuthOssTest, put_and_get_meta) { put_and_get_meta(); }
TEST_F(CachedAuthOssTest, copy_and_rename) { copy_and_rename(); }
TEST_F(CachedAuthOssTest, repeatedly_get) { repeatedly_get(); }
TEST_F(CachedAuthOssTest, symlink) { symlink(); }
TEST_F(CachedAuthOssTest, batch_get_objects) { batch_get_objects(); }
TEST_F(CachedAuthOssTest, get_object_ranges) { get_object_ranges(); }

TEST_F(CachedAuthOssTest, upload_with_options) { upload_with_options(); }
TEST_F(CustomCachedAuthOssTest, repeatedly_get) { repeatedly_get(); }

using namespace photon::objstore;
using namespace photon::net;
using namespace photon::net::http;

namespace {
ServerSideEncryption encryption(const char* algorithm, const char* key = nullptr) {
  ServerSideEncryption s;
  s.set_algorithm(algorithm);
  if (key) s.set_kms_key_id(key);
  return s;
}
ServerSideEncryption kms(const char* key = "key-1") { return encryption("KMS", key); }
ServerSideEncryption aes() { return encryption("AES256"); }
}  // namespace

struct ScriptedResponse {
  int status = 200;
  std::map<std::string, std::string> headers;
  std::string body;
};

ScriptedResponse ok200(std::string body = "", const char* alg = nullptr,
                       const char* key = nullptr) {
  ScriptedResponse r;
  if (alg) r.headers["x-oss-server-side-encryption"] = alg;
  if (key) r.headers["x-oss-server-side-encryption-key-id"] = key;
  r.headers["ETag"] = "\"e1\"";
  r.body = std::move(body);
  return r;
}

ScriptedResponse abort204() {
  ScriptedResponse r;
  r.status = 204;
  return r;
}

const char* kInitXml =
    "<InitiateMultipartUploadResult><UploadId>U1</UploadId>"
    "</InitiateMultipartUploadResult>";
const char* kCompleteXml =
    "<CompleteMultipartUploadResult></CompleteMultipartUploadResult>";
const char* kCopyXml = "<CopyObjectResult></CopyObjectResult>";

class RecordingAuthenticator : public Authenticator {
 public:
  int sign_count = 0;
  std::map<std::string, std::string> last_headers;
  int sign(Headers& headers, const SignParameters&) override {
    ++sign_count;
    last_headers.clear();
    for (auto kv : headers)
      last_headers[std::string(kv.first)] = std::string(kv.second);
    return 0;
  }
  void set_credentials(CredentialParameters&&) override {}
};

class OssSseHttpTest : public ::testing::Test {
 protected:
  ISocketServer* tcp_server = nullptr;
  HTTPServer* http_server = nullptr;
  bool owns_runtime = false;
  photon::mutex mu;
  std::vector<std::map<std::string, std::string>> requests;
  std::vector<std::string> targets;
  std::vector<ScriptedResponse> script;
  size_t next_script = 0;

  static int handler_entry(void* arg, Request& req, Response& resp,
                           std::string_view) {
    return static_cast<OssSseHttpTest*>(arg)->handle(req, resp);
  }

  int handle(Request& req, Response& resp) {
    auto len = req.headers.content_length();
    if (len > 0) {
      std::string drain(len, '\0');
      req.read(&drain[0], len);
    }
    ScriptedResponse out;
    {
      SCOPED_LOCK(mu);
      std::map<std::string, std::string> hdrs;
      for (auto kv : req.headers)
        hdrs[std::string(kv.first)] = std::string(kv.second);
      requests.push_back(std::move(hdrs));
      targets.push_back(std::string(req.target()));
      if (next_script < script.size()) {
        out = script[next_script++];
      } else if (!script.empty()) {
        out = script.back();
      }
    }
    resp.set_result(out.status);
    for (const auto& kv : out.headers) resp.headers.insert(kv.first, kv.second);
    resp.headers.content_length(out.body.size());
    if (req.verb() != Verb::HEAD && !out.body.empty())
      resp.write((void*)out.body.data(), out.body.size());
    return 0;
  }

  void SetUp() override {
    owns_runtime = photon::CURRENT == nullptr;
    if (owns_runtime) photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE);
    tcp_server = new_tcp_socket_server();
    tcp_server->timeout(1000ULL * 1000 * 10);
    tcp_server->bind_v4localhost();
    tcp_server->listen();
    http_server = new_http_server();
    http_server->add_handler({this, &OssSseHttpTest::handler_entry});
    tcp_server->set_handler(http_server->get_connection_handler());
    tcp_server->start_loop();
  }

  void TearDown() override {
    delete http_server;
    delete tcp_server;
    if (owns_runtime) photon::fini();
  }

  using CustomHeaders = std::vector<std::pair<std::string, std::string>>;
  photon::objstore::Client* make_client(RecordingAuthenticator** auth_out,
                                        CustomHeaders custom = {}) {
    ClientOptions opts;
    // The loopback fixture is plain HTTP, not a CONNECT/TLS proxy.
    opts.endpoint = "http://oss-test.example.com";
    opts.bucket = "test-bucket";
    opts.proxy = estring().appends("http://127.0.0.1:",
                                   tcp_server->getsockname().port);
    opts.retry_times = 0;
    opts.custom_headers = std::move(custom);
    *auth_out = new RecordingAuthenticator();
    return new_oss_client(opts, *auth_out);
  }

  ssize_t do_put(photon::objstore::Client* c, ObjectUploadOptions& opts) {
    char data[1] = {7};
    iovec iov{data, 1};
    return c->put_object("test-obj", &iov, 1, opts);
  }
};

TEST_F(OssSseHttpTest, response_fields_preserve_presence_and_own_values) {
  auto full = ok200("", "KMS", "key-1");
  full.headers["x-oss-server-side-data-encryption"] = "AES256";
  full.headers["x-oss-request-id"] = "request-1";
  auto empty = ok200();
  empty.headers["x-oss-server-side-encryption-key-id"] = "";
  empty.headers["x-oss-request-id"] = "";
  script = {full, empty, ok200(), full, ok200(), ok200()};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectUploadOptions opts;
  ServerSideEncryption opts_sse;
  opts.sse = &opts_sse;
  *opts.sse = kms();
  ASSERT_EQ(do_put(client, opts), 1);
  const auto snapshot = opts_sse;
  EXPECT_EQ(snapshot.flags, 0x0f);
  EXPECT_EQ(snapshot.algorithm, "KMS");
  EXPECT_EQ(snapshot.kms_key_id, "key-1");
  EXPECT_EQ(snapshot.data_algorithm, "AES256");
  EXPECT_EQ(snapshot.request_id, "request-1");
  *opts.sse = kms();
  ASSERT_EQ(do_put(client, opts), 1);
  EXPECT_FALSE(opts_sse.has_algorithm());
  EXPECT_TRUE(opts_sse.has_kms_key_id());
  EXPECT_TRUE(opts_sse.kms_key_id.empty());
  EXPECT_TRUE(opts_sse.has_request_id());
  EXPECT_TRUE(opts_sse.request_id.empty());
  EXPECT_EQ(snapshot.kms_key_id, "key-1");
  EXPECT_EQ(snapshot.request_id, "request-1");
  auto reused = snapshot;
  reused.reset_request_id();
  EXPECT_FALSE(reused.has_request_id());
  EXPECT_TRUE(reused.has_algorithm());
  reused.reset();
  EXPECT_EQ(reused.flags, 0);
  opts.sse->reset();
  ASSERT_EQ(do_put(client, opts), 1);
  EXPECT_EQ(opts_sse.flags, 0);
  opts.sse->reset();
  ASSERT_EQ(do_put(client, opts), 1);
  EXPECT_EQ(opts_sse.kms_key_id, "key-1");
  EXPECT_EQ(auth->last_headers.count("x-oss-server-side-encryption"), 0u);
  EXPECT_EQ(auth->last_headers.count("x-oss-server-side-encryption-key-id"), 0u);
  char data = 'x';
  iovec iov{&data, 1};
  ASSERT_EQ(client->append_object("test-obj", &iov, 1, 0, opts), 1);
  EXPECT_EQ(opts_sse.flags, 0);
  opts.sse = nullptr;
  ASSERT_EQ(do_put(client, opts), 1);
  EXPECT_EQ(opts.sse, nullptr);
}

TEST_F(OssSseHttpTest, put_preserves_input_on_failure_and_replaces_it_on_success) {
  struct Scenario {
    ServerSideEncryption input;
    const char* algorithm;
    const char* key;
  };
  const std::vector<Scenario> cases = {{kms(), "KMS", "different-key"},
                                       {kms(), "KMS", "third-key"},
                                       {aes(), "KMS", "other-key"},
                                       {kms(), nullptr, nullptr},
                                       {kms(""), "KMS", "service-key"}};
  auto failure = ok200("<Error><Code>ServiceUnavailable</Code></Error>");
  failure.status = 503;
  script.push_back(failure);
  for (const auto& c : cases) script.push_back(ok200("", c.algorithm, c.key));
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectUploadOptions opts;
  ServerSideEncryption opts_sse;
  opts.sse = &opts_sse;
  *opts.sse = cases.front().input;
  EXPECT_EQ(do_put(client, opts), -1);
  EXPECT_EQ(opts_sse.kms_key_id, "key-1");
  EXPECT_EQ(opts_sse.flags, cases.front().input.flags);
  for (size_t i = 0; i < cases.size(); ++i) {
    const auto& c = cases[i];
    // Retry the failed call unchanged; restore the input after each success.
    if (i > 0) *opts.sse = c.input;
    ASSERT_EQ(do_put(client, opts), 1);
    EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption"], c.input.algorithm);
    if (c.input.kms_key_id.empty()) {
      EXPECT_EQ(auth->last_headers.count("x-oss-server-side-encryption-key-id"), 0u);
    } else {
      EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption-key-id"], c.input.kms_key_id);
    }
    EXPECT_EQ(opts_sse.has_algorithm(), c.algorithm != nullptr);
    EXPECT_EQ(opts_sse.has_kms_key_id(), c.key != nullptr);
    if (c.algorithm) {
      EXPECT_EQ(opts_sse.algorithm, c.algorithm);
    }
    if (c.key) {
      EXPECT_EQ(opts_sse.kms_key_id, c.key);
    }
  }
}

TEST_F(OssSseHttpTest, invalid_parameters_and_header_failures_do_not_send) {
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  int body_calls = 0;
  auto writer = [&](IStream* out) -> ssize_t {
    ++body_calls;
    return out->write("x", 1);
  };
  BodyWriter body = writer;
  const std::vector<ServerSideEncryption> bad = {encryption(""),
                                                 encryption("kms"),
                                                 encryption("AES256", "key-1"),
                                                 kms("key\r\nInjected: value"),
                                                 encryption("KMS", "unused")};
  for (size_t i = 0; i < bad.size(); ++i) {
    auto input = bad[i];
    if (i + 1 == bad.size()) input.set_kms_key_id(std::string("a\0b", 3));
    ObjectUploadOptions opts;
    ServerSideEncryption opts_sse;
    opts.sse = &opts_sse;
    *opts.sse = input;
    EXPECT_EQ(client->put_object("obj", 1, body, opts), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_EQ(opts_sse.flags, input.flags);
    EXPECT_EQ(opts_sse.algorithm, input.algorithm);
    EXPECT_EQ(opts_sse.kms_key_id, input.kms_key_id);
  }
  auto huge = kms();
  huge.set_kms_key_id(std::string(128 * 1024, 'k'));
  ObjectUploadOptions put;
  ServerSideEncryption put_sse;
  put.sse = &put_sse;
  *put.sse = huge;
  EXPECT_EQ(client->put_object("obj", 1, body, put), -1);
  EXPECT_EQ(errno, ENOBUFS);
  EXPECT_EQ(put_sse.kms_key_id, huge.kms_key_id);
  MultipartUploadOptions init;
  ServerSideEncryption init_sse;
  init.sse = &init_sse;
  *init.sse = huge;
  void* ctx = nullptr;
  EXPECT_EQ(client->init_multipart_upload("obj", &ctx, &init), -1);
  EXPECT_EQ(errno, ENOBUFS);
  EXPECT_EQ(ctx, nullptr);
  EXPECT_EQ(init_sse.kms_key_id, huge.kms_key_id);
  ObjectCopyOptions copy;
  ServerSideEncryption copy_sse;
  copy.sse = &copy_sse;
  copy.source_meta.set_etag(std::string(128 * 1024, 'e'));
  EXPECT_EQ(client->copy_object("src", "dst", copy), -1);
  EXPECT_EQ(errno, ENOBUFS);
  copy.source_meta.set_etag("etag\r\nInjected: value");
  EXPECT_EQ(client->copy_object("src", "dst", copy), -1);
  EXPECT_EQ(errno, EINVAL);
  EXPECT_EQ(auth->sign_count, 0);
  EXPECT_EQ(body_calls, 0);
  EXPECT_TRUE(requests.empty());
}

TEST_F(OssSseHttpTest, copy_uses_source_metadata_and_returns_destination_encryption) {
  script = {ok200(kCopyXml, "KMS", "other-key")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectCopyOptions opts;
  ServerSideEncryption opts_sse;
  opts.sse = &opts_sse;
  *opts.sse = aes();
  opts.source_meta.set_etag("etag-src");
  ASSERT_EQ(client->copy_object("src", "dst", opts), 0);
  EXPECT_EQ(auth->last_headers["x-oss-copy-source-if-match"], "etag-src");
  EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption"], "AES256");
  EXPECT_EQ(opts.source_meta.etag, "etag-src");
  EXPECT_EQ(opts_sse.algorithm, "KMS");
  EXPECT_EQ(opts_sse.kms_key_id, "other-key");
  opts.sse->reset();
  ASSERT_EQ(client->copy_object("src", "dst", opts), 0);
  EXPECT_EQ(auth->last_headers.count("x-oss-server-side-encryption"), 0u);
  EXPECT_EQ(auth->last_headers.count("x-oss-server-side-encryption-key-id"), 0u);
}

TEST_F(OssSseHttpTest, multipart_only_init_has_input_and_caller_owns_abort) {
  auto failure = ok200();
  failure.status = 503;
  script = {ok200(kInitXml, "AES256"), abort204(),
            ok200(kInitXml), ok200(), ok200(), ok200(kCompleteXml, "KMS", "other-key"),
            ok200(kInitXml), ok200("", "KMS", "part-key"), failure,
            ok200("", "KMS", "next-key"), ok200(kCompleteXml, "KMS", "other-key")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ServerSideEncryption init_sse = kms();
  MultipartUploadOptions init{&init_sse};
  void* ctx = nullptr;
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, &init), 0);
  ASSERT_NE(ctx, nullptr);
  EXPECT_EQ(init_sse.algorithm, "AES256");
  EXPECT_FALSE(init_sse.has_kms_key_id());
  ASSERT_EQ(client->abort_multipart_upload(ctx), 0);
  ctx = nullptr;
  for (bool encrypted : {false, true}) {
    init_sse.reset();
    ASSERT_EQ(client->init_multipart_upload("obj", &ctx, encrypted ? &init : nullptr), 0);
    char data[4] = {};
    iovec iov{data, sizeof(data)};
    ServerSideEncryption observed;
    ObjectUploadOptions opts;
    opts.sse = &observed;
    ASSERT_EQ(client->upload_part(ctx, &iov, 1, 1, opts), (ssize_t)sizeof(data));
    EXPECT_EQ(observed.has_algorithm(), encrypted);
    if (encrypted) {
      EXPECT_EQ(observed.kms_key_id, "part-key");
      EXPECT_EQ(client->upload_part(ctx, &iov, 1, 2, opts), -1);
      EXPECT_EQ(observed.kms_key_id, "part-key");
    }
    ASSERT_EQ(client->upload_part(ctx, &iov, 1, 2, opts), (ssize_t)sizeof(data));
    EXPECT_EQ(observed.has_algorithm(), encrypted);
    if (encrypted) {
      EXPECT_EQ(observed.kms_key_id, "next-key");
    }
    ASSERT_EQ(client->complete_multipart_upload(ctx, opts), 0);
    ctx = nullptr;
    EXPECT_EQ(observed.kms_key_id, "other-key");
  }
  ASSERT_EQ(requests.size(), 11u);
  for (size_t i = 2; i < requests.size(); ++i) {
    EXPECT_EQ(requests[i].count("x-oss-server-side-encryption"), 0u);
    EXPECT_EQ(requests[i].count("x-oss-server-side-encryption-key-id"), 0u);
  }
}

TEST_F(OssSseHttpTest, init_failure_preserves_input_and_complete_owns_context) {
  script = {ok200(kInitXml), ok200("<Error><Code>InternalError</Code></Error>")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ServerSideEncryption requested = kms();
  MultipartUploadOptions init{&requested};
  EXPECT_EQ(client->init_multipart_upload("obj", nullptr, &init), -1);
  EXPECT_EQ(errno, EINVAL);
  EXPECT_EQ(requested.kms_key_id, "key-1");
  void* ctx = nullptr;
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, &init), 0);
  ServerSideEncryption observed = kms("last-part");
  ObjectUploadOptions complete;
  complete.sse = &observed;
  std::string etag = "unchanged";
  complete.etag = &etag;
  EXPECT_EQ(client->complete_multipart_upload(ctx, complete), -1);
  ctx = nullptr;
  EXPECT_EQ(errno, EIO);
  EXPECT_EQ(observed.kms_key_id, "last-part");
  EXPECT_EQ(etag, "unchanged");
  EXPECT_EQ(requests.size(), 2u);
}

TEST_F(OssSseHttpTest, crc_failure_preserves_sse_and_etag) {
  auto put_response = ok200("", "KMS", "key-1");
  put_response.headers["x-oss-hash-crc64ecma"] = "123";
  auto completed = ok200(kCompleteXml, "KMS", "key-1");
  completed.headers["x-oss-hash-crc64ecma"] = "123";
  script = {put_response, ok200(kInitXml, "KMS", "key-1"), put_response, completed};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  uint64_t crc = 999;
  std::string etag = "unchanged";
  ObjectUploadOptions put{&crc, &etag};
  ServerSideEncryption put_sse;
  put.sse = &put_sse;
  *put.sse = kms("requested-key");
  EXPECT_EQ(do_put(client, put), -1);
  EXPECT_EQ(errno, EIO);
  EXPECT_EQ(put_sse.kms_key_id, "requested-key");
  EXPECT_EQ(etag, "unchanged");
  MultipartUploadOptions init;
  ServerSideEncryption init_sse;
  init.sse = &init_sse;
  *init.sse = kms();
  void* ctx = nullptr;
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, &init), 0);
  ObjectUploadOptions part{&crc, &etag};
  ServerSideEncryption part_sse;
  part.sse = &part_sse;
  part_sse = kms("previous-part");
  EXPECT_EQ(client->upload_part(ctx, "x", 1, 1, part), -1);
  EXPECT_EQ(errno, EIO);
  EXPECT_EQ(part_sse.kms_key_id, "previous-part");
  EXPECT_EQ(etag, "unchanged");
  ObjectUploadOptions complete{&crc, &etag};
  ServerSideEncryption complete_sse;
  complete.sse = &complete_sse;
  complete_sse = kms("last-part");
  EXPECT_EQ(client->complete_multipart_upload(ctx, complete), -1);
  ctx = nullptr;
  EXPECT_EQ(errno, EIO);
  EXPECT_EQ(complete_sse.kms_key_id, "last-part");
  EXPECT_EQ(etag, "unchanged");
}

TEST_F(OssSseHttpTest, business_errors_preserve_sse_input) {
  script = {ok200("<Error><Code>InternalError</Code></Error>"),
            ok200("<Error><Code>InternalError</Code></Error>"), ok200(kInitXml),
            ok200("<Error><Code>InternalError</Code></Error>")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectCopyOptions copy;
  ServerSideEncryption copy_sse;
  copy.sse = &copy_sse;
  *copy.sse = kms();
  EXPECT_EQ(client->copy_object("src", "dst", copy), -1);
  EXPECT_EQ(errno, EIO);
  EXPECT_EQ(copy_sse.kms_key_id, "key-1");
  MultipartUploadOptions init;
  ServerSideEncryption init_sse;
  init.sse = &init_sse;
  *init.sse = kms();
  void* ctx = nullptr;
  EXPECT_EQ(client->init_multipart_upload("obj", &ctx, &init), -1);
  EXPECT_EQ(ctx, nullptr);
  EXPECT_EQ(init_sse.kms_key_id, "key-1");
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, &init), 0);
  ObjectUploadOptions complete;
  ServerSideEncryption complete_sse;
  complete.sse = &complete_sse;
  complete_sse = kms("last-part");
  EXPECT_EQ(client->complete_multipart_upload(ctx, complete), -1);
  ctx = nullptr;
  EXPECT_EQ(errno, EIO);
  EXPECT_EQ(complete_sse.kms_key_id, "last-part");
}

TEST_F(OssSseHttpTest, custom_headers_mix_with_input_without_changing_priority) {
  script = {ok200(kCopyXml, "KMS", "key-1"), ok200("", "KMS", "first-key")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth, {{"X-OSS-SERVER-SIDE-ENCRYPTION", "AES256"},
                                    {"x-oss-server-side-encryption-key-id", "custom-key"},
                                    {"X-OSS-COPY-SOURCE-IF-MATCH", "custom-etag"},
                                    {"x-oss-server-side-encryption-context", "context"}});
  DEFER(delete client);
  ObjectCopyOptions copy;
  ServerSideEncryption copy_sse;
  copy.sse = &copy_sse;
  *copy.sse = kms();
  copy.source_meta.set_etag("source-etag");
  ASSERT_EQ(client->copy_object("src", "dst", copy), 0);
  EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption"], "KMS");
  EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption-key-id"], "key-1");
  EXPECT_EQ(auth->last_headers["x-oss-copy-source-if-match"], "source-etag");
  EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption-context"], "context");
  RecordingAuthenticator* supplied_auth;
  auto supplied = make_client(&supplied_auth, {{"x-oss-server-side-encryption-key-id", "first-key"},
                                               {"X-OSS-SERVER-SIDE-ENCRYPTION-KEY-ID", "second-key"}});
  DEFER(delete supplied);
  ObjectUploadOptions put;
  ServerSideEncryption put_sse;
  put.sse = &put_sse;
  *put.sse = kms("");
  ASSERT_EQ(do_put(supplied, put), 1);
  EXPECT_EQ(supplied_auth->last_headers["x-oss-server-side-encryption-key-id"], "first-key");
}

TEST_F(OssSseHttpTest, metadata_presence_and_get_condition_survive_response_reset) {
  auto failed = ok200("<Error><Code>NoSuchKey</Code></Error>");
  failed.status = 404;
  auto get_response = ok200("x", "KMS", "key-1");
  get_response.headers["Content-Range"] = "bytes 0-0/1";
  auto mismatch = ok200("<Error><Code>PreconditionFailed</Code></Error>");
  mismatch.status = 412;
  auto unknown_size = ok200("x", "KMS", "new-key");
  unknown_size.headers["Content-Range"] = "bytes 0-0/*";
  auto unknown_plain = ok200("x");
  unknown_plain.headers["Content-Range"] = "bytes 0-0/*";
  script = {ok200("", "KMS", "key-1"), ok200(), failed, get_response, mismatch, unknown_size, unknown_plain};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ServerSideEncryption observed;
  ObjectMeta meta;
  meta.sse = &observed;
  meta.reset();
  EXPECT_EQ(meta.sse, &observed);
  ASSERT_EQ(client->head_object("obj", meta), 0);
  EXPECT_EQ(observed.kms_key_id, "key-1");
  ASSERT_EQ(client->head_object("obj", meta), 0);
  EXPECT_FALSE(observed.has_algorithm());
  observed = kms("before-failure");
  EXPECT_EQ(client->head_object("missing", meta), -1);
  EXPECT_EQ(observed.kms_key_id, "before-failure");
  meta.set_etag("version-1");
  char data;
  iovec iov{&data, 1};
  ASSERT_EQ(client->get_object_range("obj", &iov, 1, 0, &meta), 1);
  EXPECT_EQ(auth->last_headers["if-match"], "version-1");
  EXPECT_EQ(observed.kms_key_id, "key-1");
  meta.set_etag("old-version");
  EXPECT_EQ(client->get_object_range("obj", &iov, 1, 0, &meta), -1);
  EXPECT_EQ(errno, ESTALE);
  EXPECT_EQ(observed.kms_key_id, "key-1");
  EXPECT_EQ(client->get_object_range("obj", off_t{0}, size_t{0}, BodyReader{}, &meta), 0);
  EXPECT_EQ(observed.kms_key_id, "key-1");
  // Optional metadata failure must not undo bytes already delivered by the reader.
  int reader_calls = 0;
  auto reader = [&](IStream* input) -> ssize_t {
    ++reader_calls;
    return input->read(&data, 1);
  };
  ASSERT_EQ(client->get_object_range("obj", off_t{0}, size_t{1}, reader, &meta), 1);
  EXPECT_EQ(reader_calls, 1);
  EXPECT_EQ(data, 'x');
  EXPECT_EQ(observed.kms_key_id, "new-key");
  ASSERT_EQ(client->get_object_range("obj", off_t{0}, size_t{1}, reader, &meta), 1);
  EXPECT_EQ(reader_calls, 2);
  EXPECT_EQ(observed.flags, 0);
  EXPECT_TRUE(observed.kms_key_id.empty());
  EXPECT_EQ(requests.size(), 7u);
}

TEST_F(OssSseHttpTest, batch_get_replaces_per_object_sse_and_preserves_failures) {
  auto append_u32 = [](std::string& bytes, uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) bytes.push_back(static_cast<char>(value >> shift));
  };
  std::string body;
  auto append_frame = [&](uint32_t type, uint32_t ref, const std::string& payload) {
    append_u32(body, 0x01000000 | type);
    append_u32(body, ref);
    append_u32(body, static_cast<uint32_t>(payload.size()));
    append_u32(body, 0);
    body.append(payload);
    append_u32(body, 0);
  };
  auto append_meta = [&](uint32_t ref, int status, const std::string& sse) {
    std::string meta =
        "x-oss-response-code: " + std::to_string(status) +
        "\nETag: object-etag\nx-oss-object-type: Normal\nx-oss-storage-class: Standard"
        "\nLast-Modified: Wed, 01 Jan 2026 00:00:00 GMT\nx-oss-hash-crc64ecma: 0\nx-oss-object-size: 1\n";
    append_frame(0xff1, ref, meta + sse);
  };
  append_meta(2, 200, "");
  append_frame(0xff2, 2, "b");
  append_meta(1, 200,
              "x-oss-server-side-encryption: KMS\nx-oss-server-side-encryption-key-id: new-key%3A1"
              "\nx-oss-server-side-data-encryption: AES256\nx-oss-request-id: object-request\n");
  append_frame(0xff2, 1, "a");
  append_meta(3, 404, "x-oss-server-side-encryption: KMS\nx-oss-server-side-encryption-key-id: failed-key\n");
  append_frame(0xff2, 3, "missing");
  std::string end;
  append_u32(end, 3);
  append_u32(end, 2);
  append_u32(end, 200);
  append_frame(0xff4, 0, end);
  auto response = ok200(body, "KMS", "outer-header-key");
  response.headers["x-oss-request-id"] = "outer-request";
  auto failure = ok200("<Error><Code>ServiceUnavailable</Code></Error>");
  failure.status = 503;
  script = {response, failure, response};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  char data[3] = {};
  iovec iov[3];
  ObjectMeta metadata[3];
  ServerSideEncryption observed[3];
  const char* keys[] = {"kms", "plain", "missing"};
  std::vector<GetObjectParameters> params(3);
  for (size_t i = 0; i < params.size(); ++i) {
    iov[i] = {data + i, 1};
    observed[i] = kms("old-key");
    metadata[i].sse = &observed[i];
    metadata[i].set_etag("old-etag");
    params[i].object = keys[i];
    params[i].iov = &iov[i];
    params[i].iovcnt = 1;
    params[i].meta = &metadata[i];
  }
  ASSERT_EQ(client->batch_get_objects(params), 2);
  EXPECT_EQ(params[0].result, 1);
  EXPECT_EQ(metadata[0].sse, &observed[0]);
  EXPECT_EQ(observed[0].algorithm, "KMS");
  EXPECT_EQ(observed[0].kms_key_id, "new-key:1");
  EXPECT_EQ(observed[0].data_algorithm, "AES256");
  EXPECT_EQ(observed[0].request_id, "object-request");
  EXPECT_EQ(params[1].result, 1);
  EXPECT_EQ(metadata[1].sse, &observed[1]);
  EXPECT_EQ(observed[1].flags, 0);
  EXPECT_EQ(params[2].result, -ENOENT);
  EXPECT_EQ(observed[2].kms_key_id, "old-key");
  EXPECT_EQ(data[0], 'a');
  EXPECT_EQ(data[1], 'b');
  for (auto& value : observed) value = kms("old-key");
  EXPECT_EQ(client->batch_get_objects(params), -1);
  for (size_t i = 0; i < params.size(); ++i) {
    EXPECT_EQ(params[i].result, -1);
    EXPECT_EQ(metadata[i].sse, &observed[i]);
    EXPECT_EQ(observed[i].kms_key_id, "old-key");
    EXPECT_TRUE(metadata[i].has_etag());
  }
  metadata[1].sse = nullptr;
  ASSERT_EQ(client->batch_get_objects(params), 2);
  EXPECT_EQ(observed[0].kms_key_id, "new-key:1");
  EXPECT_EQ(observed[1].kms_key_id, "old-key");
  EXPECT_EQ(observed[2].kms_key_id, "old-key");
}

int main(int argc, char* argv[]) {
  ::testing::InitGoogleTest(&argc, argv);
  gflags::ParseCommandLineFlags(&argc, &argv, true);
  bool cloud = !FLAGS_ak.empty() && !FLAGS_sk.empty() && !FLAGS_endpoint.empty() && !FLAGS_bucket.empty();
  if (!cloud) {
    auto& filter = ::testing::GTEST_FLAG(filter);
    if (filter.find('-') == std::string::npos)
      filter += "-";
    else if (filter.back() != '-')
      filter += ":";
    filter += "BasicAuthOssTest.*:CachedAuthOssTest.*:CustomCachedAuthOssTest.*";
    LOG_INFO("OSS integration tests excluded: credentials not supplied");
  }
  if (cloud) photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE);
  DEFER({ if (cloud) photon::fini(); });
  return RUN_ALL_TESTS();
}
