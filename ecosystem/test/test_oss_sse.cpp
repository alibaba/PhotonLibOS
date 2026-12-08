// Offline SSE tests using loopback HTTP and a recording authenticator.

#include "../../test/gtest.h"

#include <photon/common/alog.h>
#include <photon/common/estring.h>
#include <photon/net/http/server.h>
#include <photon/net/socket.h>
#include <photon/photon.h>
#include <photon/thread/thread.h>

#include <cerrno>
#include <map>
#include <string>
#include <vector>

#include "../oss.h"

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
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE);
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
    photon::fini();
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
  script = {full, empty, ok200()};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectUploadOptions opts;
  opts.sse.set(kms());
  ASSERT_EQ(do_put(client, opts), 1);
  ASSERT_TRUE(opts.sse_response.has_value());
  const auto snapshot = opts.sse_response.value();
  EXPECT_EQ(snapshot.flags, 0x0f);
  EXPECT_EQ(snapshot.algorithm, "KMS");
  EXPECT_EQ(snapshot.kms_key_id, "key-1");
  EXPECT_EQ(snapshot.data_algorithm, "AES256");
  EXPECT_EQ(snapshot.request_id, "request-1");
  ASSERT_EQ(do_put(client, opts), 1);
  ASSERT_TRUE(opts.sse_response.has_value());
  EXPECT_FALSE(opts.sse_response.value().has_algorithm());
  EXPECT_TRUE(opts.sse_response.value().has_kms_key_id());
  EXPECT_TRUE(opts.sse_response.value().kms_key_id.empty());
  EXPECT_TRUE(opts.sse_response.value().has_request_id());
  EXPECT_TRUE(opts.sse_response.value().request_id.empty());
  EXPECT_EQ(snapshot.kms_key_id, "key-1");
  EXPECT_EQ(snapshot.request_id, "request-1");
  auto reused = snapshot;
  reused.reset_request_id();
  EXPECT_FALSE(reused.has_request_id());
  EXPECT_TRUE(reused.has_algorithm());
  reused.reset();
  EXPECT_EQ(reused.flags, 0);
  opts.sse.reset();
  ASSERT_EQ(do_put(client, opts), 1);
  EXPECT_TRUE(opts.sse_response.has_value());
  EXPECT_EQ(opts.sse_response.value().flags, 0);
}

TEST_F(OssSseHttpTest, put_encodes_input_and_returns_separate_actual_response) {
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
  opts.sse.set(cases.front().input);
  EXPECT_EQ(do_put(client, opts), -1);
  ASSERT_TRUE(opts.sse.has_value());
  EXPECT_EQ(opts.sse.value().kms_key_id, "key-1");
  EXPECT_FALSE(opts.sse_response.has_value());
  for (size_t i = 0; i < cases.size(); ++i) {
    const auto& c = cases[i];
    // The first two successes reuse the original input without restoring it.
    if (i > 1) opts.sse.set(c.input);
    ASSERT_EQ(do_put(client, opts), 1);
    EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption"], c.input.algorithm);
    EXPECT_EQ(opts.sse.value().kms_key_id, c.input.kms_key_id);
    if (c.input.kms_key_id.empty()) {
      EXPECT_EQ(auth->last_headers.count("x-oss-server-side-encryption-key-id"), 0u);
    } else {
      EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption-key-id"], c.input.kms_key_id);
    }
    ASSERT_TRUE(opts.sse_response.has_value());
    EXPECT_EQ(opts.sse_response.value().has_algorithm(), c.algorithm != nullptr);
    EXPECT_EQ(opts.sse_response.value().has_kms_key_id(), c.key != nullptr);
    if (c.algorithm) {
      EXPECT_EQ(opts.sse_response.value().algorithm, c.algorithm);
    }
    if (c.key) {
      EXPECT_EQ(opts.sse_response.value().kms_key_id, c.key);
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
  const std::vector<ServerSideEncryption> bad = {ServerSideEncryption{},
                                                 encryption(""),
                                                 encryption("kms"),
                                                 encryption("AES256", "key-1"),
                                                 kms("key\r\nInjected: value"),
                                                 encryption("KMS", "unused")};
  for (size_t i = 0; i < bad.size(); ++i) {
    auto input = bad[i];
    if (i + 1 == bad.size()) input.set_kms_key_id(std::string("a\0b", 3));
    ObjectUploadOptions opts;
    opts.sse.set(input);
    EXPECT_EQ(client->put_object("obj", 1, body, opts), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_FALSE(opts.sse_response.has_value());
  }
  auto huge = kms();
  huge.set_kms_key_id(std::string(128 * 1024, 'k'));
  ObjectUploadOptions put;
  put.sse.set(huge);
  EXPECT_EQ(client->put_object("obj", 1, body, put), -1);
  EXPECT_EQ(errno, ENOBUFS);
  EXPECT_FALSE(put.sse_response.has_value());
  MultipartUploadOptions init;
  init.sse.set(huge);
  void* ctx = nullptr;
  EXPECT_EQ(client->init_multipart_upload("obj", &ctx, init), -1);
  EXPECT_EQ(errno, ENOBUFS);
  EXPECT_EQ(ctx, nullptr);
  EXPECT_FALSE(init.sse_response.has_value());
  ObjectCopyOptions copy;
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
  opts.sse.set(aes());
  opts.source_meta.set_etag("etag-src");
  ASSERT_EQ(client->copy_object("src", "dst", opts), 0);
  EXPECT_EQ(auth->last_headers["x-oss-copy-source-if-match"], "etag-src");
  EXPECT_EQ(auth->last_headers["x-oss-server-side-encryption"], "AES256");
  EXPECT_EQ(opts.source_meta.etag, "etag-src");
  ASSERT_TRUE(opts.sse.has_value());
  EXPECT_EQ(opts.sse.value().algorithm, "AES256");
  ASSERT_TRUE(opts.sse_response.has_value());
  EXPECT_EQ(opts.sse_response.value().algorithm, "KMS");
  EXPECT_EQ(opts.sse_response.value().kms_key_id, "other-key");
}

TEST_F(OssSseHttpTest, multipart_only_init_has_input_and_caller_owns_abort) {
  script = {ok200(kInitXml, "AES256"),
            abort204(),
            ok200(kInitXml),
            ok200(),
            ok200(),
            ok200(kCompleteXml, "KMS", "other-key")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  MultipartUploadOptions init;
  init.sse.set(kms());
  void* ctx = nullptr;
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, init), 0);
  ASSERT_NE(ctx, nullptr);
  ASSERT_TRUE(init.sse_response.has_value());
  ASSERT_TRUE(init.sse.has_value());
  EXPECT_EQ(init.sse.value().algorithm, "KMS");
  EXPECT_EQ(init.sse.value().kms_key_id, "key-1");
  EXPECT_EQ(init.sse_response.value().algorithm, "AES256");
  EXPECT_EQ(requests.size(), 1u);
  ASSERT_EQ(client->abort_multipart_upload(ctx), 0);
  ctx = nullptr;
  init.sse.reset();
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, init), 0);
  char data[4] = {};
  iovec iov{data, sizeof(data)};
  ObjectUploadOptions part;
  ASSERT_EQ(client->upload_part(ctx, &iov, 1, 1, part), (ssize_t)sizeof(data));
  EXPECT_TRUE(part.sse_response.has_value());
  EXPECT_FALSE(part.sse.has_value());
  ASSERT_EQ(client->upload_part(ctx, &iov, 1, 2, part), (ssize_t)sizeof(data));
  EXPECT_FALSE(part.sse.has_value());
  ObjectUploadOptions complete;
  ASSERT_EQ(client->complete_multipart_upload(ctx, complete), 0);
  ctx = nullptr;
  ASSERT_TRUE(complete.sse_response.has_value());
  EXPECT_EQ(complete.sse_response.value().kms_key_id, "other-key");
  ASSERT_EQ(requests.size(), 6u);
  for (size_t i = 2; i < requests.size(); ++i) {
    EXPECT_EQ(requests[i].count("x-oss-server-side-encryption"), 0u);
    EXPECT_EQ(requests[i].count("x-oss-server-side-encryption-key-id"), 0u);
  }
}

TEST_F(OssSseHttpTest, multipart_misuse_clears_result_and_preserves_ownership_rules) {
  script = {ok200(kInitXml), abort204(), ok200(kInitXml)};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  MultipartUploadOptions init;
  init.sse.set(kms());
  void* ctx = nullptr;
  EXPECT_EQ(client->init_multipart_upload("obj", nullptr, init), -1);
  EXPECT_EQ(errno, EINVAL);
  EXPECT_FALSE(init.sse_response.has_value());
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, init), 0);
  char data[4] = {};
  iovec iov{data, sizeof(data)};
  ObjectUploadOptions part;
  part.sse.set(aes());
  EXPECT_EQ(client->upload_part(ctx, &iov, 1, 1, part), -1);
  EXPECT_EQ(errno, EINVAL);
  EXPECT_FALSE(part.sse_response.has_value());
  part.sse.set(aes());
  EXPECT_EQ(client->append_object("obj", &iov, 1, 0, part), -1);
  EXPECT_FALSE(part.sse_response.has_value());
  ASSERT_EQ(client->abort_multipart_upload(ctx), 0);
  ctx = nullptr;
  init.sse.reset();
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, init), 0);
  ObjectUploadOptions complete;
  complete.sse.set(kms());
  std::string etag = "unchanged";
  complete.etag = &etag;
  EXPECT_EQ(client->complete_multipart_upload(ctx, complete), -1);
  ctx = nullptr;
  EXPECT_EQ(errno, EINVAL);
  EXPECT_FALSE(complete.sse_response.has_value());
  EXPECT_EQ(etag, "unchanged");
  EXPECT_EQ(requests.size(), 3u);
}

TEST_F(OssSseHttpTest, crc_failure_keeps_actual_encryption_but_not_etag) {
  auto put_response = ok200("", "KMS", "key-1");
  put_response.headers["x-oss-hash-crc64ecma"] = "123";
  auto completed = ok200(kCompleteXml, "KMS", "key-1");
  completed.headers["x-oss-hash-crc64ecma"] = "123";
  script = {put_response, ok200(kInitXml, "KMS", "key-1"), completed};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  uint64_t crc = 999;
  std::string etag = "unchanged";
  ObjectUploadOptions put{&crc, &etag};
  put.sse.set(kms());
  EXPECT_EQ(do_put(client, put), -1);
  EXPECT_EQ(errno, EIO);
  ASSERT_TRUE(put.sse_response.has_value());
  EXPECT_EQ(put.sse_response.value().kms_key_id, "key-1");
  EXPECT_EQ(etag, "unchanged");
  MultipartUploadOptions init;
  init.sse.set(kms());
  void* ctx = nullptr;
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, init), 0);
  ObjectUploadOptions complete{&crc, &etag};
  EXPECT_EQ(client->complete_multipart_upload(ctx, complete), -1);
  ctx = nullptr;
  EXPECT_EQ(errno, EIO);
  ASSERT_TRUE(complete.sse_response.has_value());
  EXPECT_EQ(etag, "unchanged");
}

TEST_F(OssSseHttpTest, business_errors_clear_response_without_losing_requested_policy) {
  script = {ok200("<Error><Code>InternalError</Code></Error>"), ok200(kInitXml),
            ok200("<Error><Code>InternalError</Code></Error>")};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectCopyOptions copy;
  copy.sse.set(kms());
  EXPECT_EQ(client->copy_object("src", "dst", copy), -1);
  EXPECT_EQ(errno, EIO);
  EXPECT_FALSE(copy.sse_response.has_value());
  MultipartUploadOptions init;
  void* ctx = nullptr;
  ASSERT_EQ(client->init_multipart_upload("obj", &ctx, init), 0);
  ObjectUploadOptions complete;
  EXPECT_EQ(client->complete_multipart_upload(ctx, complete), -1);
  ctx = nullptr;
  EXPECT_EQ(errno, EIO);
  EXPECT_FALSE(complete.sse_response.has_value());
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
  copy.sse.set(kms());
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
  put.sse.set(kms(""));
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
  script = {ok200("", "KMS", "key-1"), ok200(), failed, get_response, mismatch};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  ObjectMeta meta;
  ASSERT_EQ(client->head_object("obj", meta), 0);
  EXPECT_TRUE(meta.has_sse());
  EXPECT_EQ(meta.sse.kms_key_id, "key-1");
  ASSERT_EQ(client->head_object("obj", meta), 0);
  EXPECT_TRUE(meta.has_sse());
  EXPECT_FALSE(meta.sse.has_algorithm());
  EXPECT_EQ(client->head_object("missing", meta), -1);
  EXPECT_FALSE(meta.has_sse());
  meta.set_etag("version-1");
  char data;
  iovec iov{&data, 1};
  ASSERT_EQ(client->get_object_range("obj", &iov, 1, 0, &meta), 1);
  EXPECT_EQ(auth->last_headers["if-match"], "version-1");
  EXPECT_TRUE(meta.has_sse());
  meta.set_etag("old-version");
  EXPECT_EQ(client->get_object_range("obj", &iov, 1, 0, &meta), -1);
  EXPECT_EQ(errno, ESTALE);
  EXPECT_FALSE(meta.has_sse());
  meta.set_sse(kms());
  EXPECT_EQ(client->get_object_range("obj", off_t{0}, size_t{0}, BodyReader{}, &meta), 0);
  EXPECT_FALSE(meta.has_sse());
  EXPECT_EQ(requests.size(), 5u);
}

// An old-style consumer implements only the two-argument Init entry point.
class LegacySseClient : public photon::objstore::Client {
 public:
  int init_calls = 0;
  int put_bucket(std::string_view) override { return -1; }
  int delete_bucket() override { return -1; }
  int list_objects(std::string_view, ListObjectsCallback, ListObjectsParameters, std::string*, RequestTrace*) override {
    return -1;
  }
  int head_object(std::string_view, ObjectHeaderMeta&, RequestTrace*) override { return -1; }
  ssize_t get_object_range(std::string_view, off_t, size_t, BodyReader, ObjectHeaderMeta*, RequestTrace*) override {
    return -1;
  }
  int get_object_ranges(std::string_view, std::vector<GetRangeParameters>&, RequestTrace*) override { return -1; }
  int batch_get_objects(std::vector<GetObjectParameters>&, RequestTrace*) override { return -1; }
  ssize_t put_object(std::string_view, size_t, BodyWriter, ObjectUploadOptions&, RequestTrace*) override { return -1; }
  ssize_t append_object(std::string_view, const iovec*, int, off_t, ObjectUploadOptions&, RequestTrace*) override {
    return -1;
  }
  int copy_object(std::string_view, std::string_view, ObjectCopyOptions&) override { return -1; }
  int init_multipart_upload(std::string_view, void** ctx) override {
    ++init_calls;
    *ctx = this;
    return 0;
  }
  ssize_t upload_part(void*, size_t, int, BodyWriter, ObjectUploadOptions&) override { return -1; }
  int upload_part_copy(void*, off_t, size_t, int, std::string_view, ObjectPartCopyOptions&) override { return -1; }
  int complete_multipart_upload(void*, ObjectUploadOptions&) override { return -1; }
  int abort_multipart_upload(void*) override { return -1; }
  int delete_objects(const std::vector<std::string_view>&, std::string_view) override { return -1; }
  int delete_object(std::string_view) override { return -1; }
  int rename_object(std::string_view, std::string_view, bool, bool) override { return -1; }
  int put_symlink(std::string_view, std::string_view) override { return -1; }
  int get_symlink(std::string_view, std::string&) override { return -1; }
  int get_object_meta(std::string_view, ObjectMeta&) override { return -1; }
  void set_credentials(CredentialParameters&&) override {}
};

TEST(OssSseHelpers, legacy_init_does_not_drop_requested_encryption) {
  LegacySseClient legacy;
  photon::objstore::Client& client = legacy;
  MultipartUploadOptions init;
  void* ctx = nullptr;
  EXPECT_EQ(client.init_multipart_upload("obj", &ctx, init), 0);
  EXPECT_EQ(ctx, &legacy);
  EXPECT_EQ(legacy.init_calls, 1);
  EXPECT_FALSE(init.sse_response.has_value());
  init.sse.set(kms());
  EXPECT_EQ(client.init_multipart_upload("obj", &ctx, init), -1);
  EXPECT_EQ(errno, EOPNOTSUPP);
  EXPECT_EQ(ctx, nullptr);
  EXPECT_EQ(legacy.init_calls, 1);
  EXPECT_TRUE(init.sse.has_value());
  EXPECT_EQ(init.sse.value().kms_key_id, "key-1");
  EXPECT_FALSE(init.sse_response.has_value());
}

TEST_F(OssSseHttpTest, batch_get_replaces_per_object_sse_and_clears_failures) {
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
  script = {response, failure};
  RecordingAuthenticator* auth;
  auto client = make_client(&auth);
  DEFER(delete client);
  char data[3] = {};
  iovec iov[3];
  ObjectMeta metadata[3];
  const char* keys[] = {"kms", "plain", "missing"};
  std::vector<GetObjectParameters> params(3);
  for (size_t i = 0; i < params.size(); ++i) {
    iov[i] = {data + i, 1};
    metadata[i].set_sse(kms("old-key"));
    metadata[i].set_etag("old-etag");
    params[i].object = keys[i];
    params[i].iov = &iov[i];
    params[i].iovcnt = 1;
    params[i].meta = &metadata[i];
  }
  ASSERT_EQ(client->batch_get_objects(params), 2);
  EXPECT_EQ(params[0].result, 1);
  EXPECT_TRUE(metadata[0].has_sse());
  EXPECT_EQ(metadata[0].sse.algorithm, "KMS");
  EXPECT_EQ(metadata[0].sse.kms_key_id, "new-key:1");
  EXPECT_EQ(metadata[0].sse.data_algorithm, "AES256");
  EXPECT_EQ(metadata[0].sse.request_id, "object-request");
  EXPECT_EQ(params[1].result, 1);
  EXPECT_TRUE(metadata[1].has_sse());
  EXPECT_EQ(metadata[1].sse.flags, 0);
  EXPECT_EQ(params[2].result, -ENOENT);
  EXPECT_FALSE(metadata[2].has_sse());
  EXPECT_EQ(data[0], 'a');
  EXPECT_EQ(data[1], 'b');
  for (auto& meta : metadata) meta.set_sse(kms("old-key"));
  EXPECT_EQ(client->batch_get_objects(params), -1);
  for (size_t i = 0; i < params.size(); ++i) {
    EXPECT_EQ(params[i].result, -1);
    EXPECT_FALSE(metadata[i].has_sse());
    EXPECT_FALSE(metadata[i].sse.has_kms_key_id());
    EXPECT_TRUE(metadata[i].has_etag());
  }
}
