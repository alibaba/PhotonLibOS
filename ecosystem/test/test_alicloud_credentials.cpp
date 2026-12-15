/*
Copyright 2026 The Photon Authors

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

#include "../alicloud_credentials.h"

#include <errno.h>
#include <stdlib.h>

#include <string>

#include <photon/common/estring.h>
#include <photon/net/http/server.h>
#include <photon/net/socket.h>
#include <photon/photon.h>
#include <photon/thread/thread.h>
#include "../../test/gtest.h"

using namespace photon;
using namespace photon::alicloud;
using namespace photon::net;
using namespace photon::net::http;

namespace {

class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value) : name_(name) {
        auto old = getenv(name);
        had_ = old != nullptr;
        if (had_) old_ = old;
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
    }
    ~ScopedEnv() {
        if (had_)
            setenv(name_.c_str(), old_.c_str(), 1);
        else
            unsetenv(name_.c_str());
    }

private:
    std::string name_;
    std::string old_;
    bool had_ = false;
};

class MockCredentialHandler : public HTTPHandler {
public:
    int handle_request(Request& req, Response& resp,
                       std::string_view) override {
        requests++;
        target.assign(req.target().data(), req.target().size());
        resp.set_result(status);
        resp.headers.content_length(body.size());
        if (!body.empty())
            resp.write(body.data(), body.size());
        return 0;
    }

    int status = 200;
    std::string body;
    int requests = 0;
    std::string target;
};

class CredentialsHttpTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE), 0);
        tcp = new_tcp_socket_server();
        ASSERT_NE(tcp, nullptr);
        tcp->timeout(5ULL * 1000 * 1000);
        ASSERT_EQ(tcp->bind_v4localhost(), 0);
        ASSERT_EQ(tcp->listen(), 0);
        http = new_http_server();
        ASSERT_NE(http, nullptr);
        http->add_handler(&handler);
        tcp->set_handler(http->get_connection_handler());
        ASSERT_EQ(tcp->start_loop(), 0);
    }

    void TearDown() override {
        delete http;
        http = nullptr;
        delete tcp;
        tcp = nullptr;
        photon::fini();
    }

    std::string url(std::string_view path = "/credentials") const {
        return estring().appends("http://127.0.0.1:", tcp->getsockname().port,
                                 path);
    }

    MockCredentialHandler handler;
    ISocketServer* tcp = nullptr;
    HTTPServer* http = nullptr;
};

}  // namespace

TEST(AlibabaCloudCredentials, StaticProvider) {
    auto provider = new_static_credential_provider("ak", "sk", "token");
    ASSERT_NE(provider, nullptr);
    DEFER(delete provider);
    auto creds = provider->get_credentials();
    ASSERT_NE(creds, nullptr);
    EXPECT_EQ(creds->accessKeyId, "ak");
    EXPECT_EQ(creds->accessKeySecret, "sk");
    EXPECT_EQ(creds->securityToken, "token");
}

TEST(AlibabaCloudCredentials, StaticProviderRejectsEmptyFields) {
    errno = 0;
    EXPECT_EQ(new_static_credential_provider("", "sk"), nullptr);
    EXPECT_EQ(errno, EINVAL);

    errno = 0;
    EXPECT_EQ(new_static_credential_provider("ak", "", "token"), nullptr);
    EXPECT_EQ(errno, EINVAL);
}

TEST(AlibabaCloudCredentials, EnvironmentProvider) {
    ScopedEnv id("ALIBABA_CLOUD_ACCESS_KEY_ID", "env-ak");
    ScopedEnv secret("ALIBABA_CLOUD_ACCESS_KEY_SECRET", "env-sk");
    ScopedEnv token("ALIBABA_CLOUD_SECURITY_TOKEN", "env-token");

    auto provider = new_env_credential_provider();
    ASSERT_NE(provider, nullptr);
    DEFER(delete provider);
    auto creds = provider->get_credentials();
    ASSERT_NE(creds, nullptr);
    EXPECT_EQ(creds->accessKeyId, "env-ak");
    EXPECT_EQ(creds->accessKeySecret, "env-sk");
    EXPECT_EQ(creds->securityToken, "env-token");
}

TEST(AlibabaCloudCredentials, EnvironmentProviderRequiresIdAndSecret) {
    ScopedEnv id("ALIBABA_CLOUD_ACCESS_KEY_ID", nullptr);
    ScopedEnv secret("ALIBABA_CLOUD_ACCESS_KEY_SECRET", nullptr);

    errno = 0;
    EXPECT_EQ(new_env_credential_provider(), nullptr);
    EXPECT_EQ(errno, ENOENT);
}

TEST(AlibabaCloudCredentials, ValidatesRoleNameAndUri) {
    errno = 0;
    EXPECT_EQ(new_instance_ram_role_credential_provider("bad/role"), nullptr);
    EXPECT_EQ(errno, EINVAL);

    auto role_provider = new_instance_ram_role_credential_provider("my-role");
    ASSERT_NE(role_provider, nullptr);
    delete role_provider;

    ScopedEnv uri("ALIBABA_CLOUD_CREDENTIALS_URI", nullptr);
    errno = 0;
    EXPECT_EQ(new_uri_credential_provider(), nullptr);
    EXPECT_EQ(errno, ENOENT);
}

TEST(AlibabaCloudCredentials, DefaultChainEmptyWhenDisabled) {
    ScopedEnv id("ALIBABA_CLOUD_ACCESS_KEY_ID", nullptr);
    ScopedEnv secret("ALIBABA_CLOUD_ACCESS_KEY_SECRET", nullptr);
    ScopedEnv uri("ALIBABA_CLOUD_CREDENTIALS_URI", nullptr);
    ScopedEnv disabled("ALIBABA_CLOUD_ECS_METADATA_DISABLED", "TRUE");

    errno = 0;
    EXPECT_EQ(new_default_credential_provider(), nullptr);
    EXPECT_EQ(errno, ENOENT);
}

TEST_F(CredentialsHttpTest, UriProviderFetchesAndCachesUntilRefresh) {
    handler.body =
        R"({"AccessKeyId":"uri-ak","AccessKeySecret":"uri-sk",)"
        R"("SecurityToken":"uri-token",)"
        R"("Expiration":"2099-01-01T00:00:00Z","Code":"Success"})";

    auto provider = new_uri_credential_provider(url("/creds"));
    ASSERT_NE(provider, nullptr);
    DEFER(delete provider);

    auto creds = provider->get_credentials();
    ASSERT_NE(creds, nullptr);
    EXPECT_EQ(creds->accessKeyId, "uri-ak");
    EXPECT_EQ(creds->accessKeySecret, "uri-sk");
    EXPECT_EQ(creds->securityToken, "uri-token");
    EXPECT_EQ(handler.requests, 1);
    EXPECT_EQ(handler.target, "/creds");

    creds = provider->get_credentials();
    ASSERT_NE(creds, nullptr);
    EXPECT_EQ(handler.requests, 1);
}

TEST_F(CredentialsHttpTest, UriProviderRejectsFailedReply) {
    handler.body = R"({"Code":"Failure","Message":"denied"})";

    auto provider = new_uri_credential_provider(url());
    ASSERT_NE(provider, nullptr);
    DEFER(delete provider);

    errno = 0;
    EXPECT_EQ(provider->get_credentials(), nullptr);
    EXPECT_EQ(errno, EIO);
}

TEST_F(CredentialsHttpTest, DefaultChainFallsBackToCredentialsUri) {
    ScopedEnv id("ALIBABA_CLOUD_ACCESS_KEY_ID", nullptr);
    ScopedEnv secret("ALIBABA_CLOUD_ACCESS_KEY_SECRET", nullptr);
    ScopedEnv disabled("ALIBABA_CLOUD_ECS_METADATA_DISABLED", "true");
    ScopedEnv uri("ALIBABA_CLOUD_CREDENTIALS_URI", url("/default-creds").c_str());
    handler.body =
        R"({"AccessKeyId":"default-ak","AccessKeySecret":"default-sk",)"
        R"("SecurityToken":"default-token",)"
        R"("Expiration":"2099-01-01T00:00:00Z","Code":"Success"})";

    auto provider = new_default_credential_provider();
    ASSERT_NE(provider, nullptr);
    DEFER(delete provider);
    auto creds = provider->get_credentials();
    ASSERT_NE(creds, nullptr);
    EXPECT_EQ(creds->accessKeyId, "default-ak");
    EXPECT_EQ(creds->accessKeySecret, "default-sk");
    EXPECT_EQ(creds->securityToken, "default-token");
    EXPECT_EQ(handler.requests, 1);
    EXPECT_EQ(handler.target, "/default-creds");
}
