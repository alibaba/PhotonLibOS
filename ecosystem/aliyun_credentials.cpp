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

#include "aliyun_credentials.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <atomic>
#include <memory>
#include <utility>
#include <vector>

#include <photon/common/alog-stdstring.h>
#include <photon/common/alog.h>
#include <photon/common/estring.h>
#include <photon/common/timeout.h>
#include <photon/ecosystem/simple_dom.h>
#include <photon/net/http/client.h>
#include <photon/thread/thread.h>

namespace photon {
namespace aliyun {

namespace {

using net::http::Verb;
using HTTP_STACK_OP = net::http::Client::OperationOnStack<16 * 1024 - 1>;

constexpr char kImdsRolesPath[] = "http://100.100.100.200/latest/meta-data/ram/security-credentials/";
constexpr int64_t kMaxResponseSize = 1 << 20;
constexpr uint64_t kRefreshMarginUs = 60 * 1000 * 1000;
constexpr uint64_t kRetryIntervalUs = 5 * 60 * 1000 * 1000;
constexpr uint64_t kFetchTimeoutUs = 2 * 1000 * 1000;

static bool valid_role_name(std::string_view name) {
    if (name.empty() || name.size() > 128) return false;
    for (unsigned char c : name)
        if (!isalnum(c) && c != '-' && c != '_' && c != '.') return false;
    return true;
}

// The view points into the in-place-parsed JSON body, so the byte right after
// it can be overwritten with '\0' instead of copying the text out first.
static time_t parse_iso8601_utc(std::string_view text) {
    if (text.empty()) return 0;
    assert(text[text.size()] == '\0');
    struct tm tm;
    return !strptime(text.data(), "%Y-%m-%dT%H:%M:%SZ", &tm) ? 0 : timegm(&tm);
}

// The URL itself is not logged: a user-provided credentials URI may carry
// secrets in its query string.
static int http_get(net::http::Client* client, std::string_view url,
             std::string& body) {
    HTTP_STACK_OP op(client, Verb::GET, url);
    op.timeout = Timeout(kFetchTimeoutUs);
    op.retry = 0;
    op.follow = 0;  // a credentials endpoint must never redirect us
    op.call();
    if (op.status_code != 200)
        LOG_ERROR_RETURN(EIO, -1, "credentials endpoint request failed, http `",
                         op.status_code);
    auto len = op.resp.headers.content_length();
    if (len < 0 || len > kMaxResponseSize)
        LOG_ERROR_RETURN(EIO, -1, "invalid credentials response length `", len);
    body.resize(len);
    if (len > 0 && op.resp.read(&body[0], len) != (ssize_t)len)
        LOG_ERROR_RETURN(EIO, -1, "failed to read credentials response");
    return 0;
}

class StaticProvider : public CredentialProvider {
public:
    explicit StaticProvider(CredentialParameters creds) : m_creds(std::move(creds)) {}

    const CredentialParameters* get_credentials() override { return &m_creds; }

private:
    CredentialParameters m_creds;
};

// The environment is read once, when the provider is created.
class EnvProvider : public CredentialProvider {
public:
    EnvProvider() {
        auto id = getenv("ALIBABA_CLOUD_ACCESS_KEY_ID");
        if (id) m_creds.accessKeyId = id;
        auto secret = getenv("ALIBABA_CLOUD_ACCESS_KEY_SECRET");
        if (secret) m_creds.accessKeySecret = secret;
        auto token = getenv("ALIBABA_CLOUD_SECURITY_TOKEN");
        if (token) m_creds.securityToken = token;
    }

    const CredentialParameters* get_credentials() override {
        if (m_creds.accessKeyId.empty() || m_creds.accessKeySecret.empty())
            LOG_ERROR_RETURN(ENOENT, nullptr, "ALIBABA_CLOUD_ACCESS_KEY_ID and "
                             "ALIBABA_CLOUD_ACCESS_KEY_SECRET must be set");
        return &m_creds;
    }

private:
    CredentialParameters m_creds;
};

// Base for providers that fetch temporary credentials and refresh them shortly
// before expiry. get_credentials() is serialized; credentials live in two
// slots so a pointer handed out to a concurrent caller stays intact across a
// refresh without allocating.
class RefreshableProvider : public CredentialProvider {
public:
    RefreshableProvider() : m_http(net::http::new_http_client()) {}
    ~RefreshableProvider() override { delete m_http; }

    const CredentialParameters* get_credentials() override {
        SCOPED_LOCK(m_mutex);
        if (!m_ready || photon::now >= m_refresh_at)
            if (refresh() < 0) return nullptr;
        return &m_creds[m_current];
    }

protected:
    virtual int refresh() = 0;

    // Parses the metadata-style JSON reply shared by the instance metadata
    // service and credentials URI providers, and schedules the next refresh.
    // Parsing may modify `body` in place, but the caller discards it after.
    int update_from_reply(std::string& body, std::string_view source) {
        auto doc = SimpleDOM::parse(&body[0], body.size(), SimpleDOM::DOC_JSON);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse ` credentials", source);
        auto code = doc["Code"].to_string_view();
        if (!code.empty() && code != "Success")
            LOG_ERROR_RETURN(EIO, -1, "` returned code `", source, code);
        auto accessKeyId = doc["AccessKeyId"].to_string_view();
        auto accessKeySecret = doc["AccessKeySecret"].to_string_view();
        auto securityToken = doc["SecurityToken"].to_string_view();
        if (accessKeyId.empty() || accessKeySecret.empty() || securityToken.empty())
            LOG_ERROR_RETURN(EIO, -1, "incomplete ` credentials", source);

        auto& creds = m_creds[m_current ^ 1];
        creds.accessKeyId.assign(accessKeyId);
        creds.accessKeySecret.assign(accessKeySecret);
        creds.securityToken.assign(securityToken);

        auto expiration = parse_iso8601_utc(doc["Expiration"].to_string_view());
        if (expiration <= 0) {
            LOG_WARN("` credentials have no valid expiration", source);
            m_refresh_at = photon::now + kRetryIntervalUs;
        } else {
            time_t now_s = time(nullptr);
            uint64_t ttl_us = expiration > now_s
                                  ? (uint64_t)(expiration - now_s) * 1000000
                                  : 0;
            m_refresh_at =
                photon::now + (ttl_us > kRefreshMarginUs
                                   ? ttl_us - kRefreshMarginUs
                                   : 0);
        }
        m_current ^= 1;
        m_ready = true;
        return 0;
    }

    net::http::Client* m_http = nullptr;
    photon::mutex m_mutex;
    CredentialParameters m_creds[2];
    uint64_t m_refresh_at = 0;
    uint8_t m_current = 0;
    bool m_ready = false;
};

class UriProvider : public RefreshableProvider {
public:
    explicit UriProvider(std::string uri) : m_uri(std::move(uri)) {}

protected:
    int refresh() override {
        std::string body;
        int r = http_get(m_http, m_uri, body);
        if (r < 0) return r;
        return update_from_reply(body, "credentials URI");
    }

protected:
    std::string m_uri;
};

class EcsRamRoleProvider : public UriProvider {
public:
    explicit EcsRamRoleProvider(std::string_view role_name) :
                    UriProvider(get_uri(role_name)) { }

protected:
    std::string get_uri(std::string_view role_name) {
        if (!role_name.empty()) {
            return estring().appends(kImdsRolesPath, role_name);
        } else {
            auto env = getenv("ALIBABA_CLOUD_ECS_METADATA");
            if (env && *env)
                return estring().appends(kImdsRolesPath, env);
        }
        return {};
    }
    int refresh() override {
        if (m_uri.empty()) {
            std::string role;
            int r = http_get(m_http, kImdsRolesPath, role);
            if (r < 0) return r;
            auto name = estring_view(role).trim();
            if (!valid_role_name(name))
                LOG_ERROR_RETURN(EIO, -1, "invalid instance RAM role name from metadata: ", name);
            m_uri = estring().appends(kImdsRolesPath, name);
        }
        return UriProvider::refresh();
    }
};

class DefaultProvider : public CredentialProvider {
public:
    void add(CredentialProvider* provider) {
        if (provider) m_providers.emplace_back(provider);
    }

    bool empty() const { return m_providers.empty(); }

    const CredentialParameters* get_credentials() override {
        auto count = m_providers.size();
        auto last = m_last.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; i++) {
            auto idx = last < count ? (last + i) % count : i;
            auto* creds = m_providers[idx]->get_credentials();
            if (creds) {
                m_last.store(idx, std::memory_order_relaxed);
                return creds;
            }
        }
        LOG_ERROR_RETURN(ENOENT, nullptr, "no Alibaba Cloud credentials available");
    }

private:
    std::vector<std::unique_ptr<CredentialProvider>> m_providers;
    std::atomic<size_t> m_last{size_t(-1)};
};

}  // namespace

CredentialProvider* new_static_credential_provider(
    std::string_view access_key_id, std::string_view access_key_secret,
    std::string_view security_token) {
    if (access_key_id.empty() || access_key_secret.empty())
        LOG_ERROR_RETURN(EINVAL, nullptr, "empty Alibaba Cloud credentials");
    return new StaticProvider({std::string(access_key_id),
                               std::string(access_key_secret),
                               std::string(security_token)});
}

CredentialProvider* new_env_credential_provider() {
    auto id = getenv("ALIBABA_CLOUD_ACCESS_KEY_ID");
    auto secret = getenv("ALIBABA_CLOUD_ACCESS_KEY_SECRET");
    if (!id || !*id || !secret || !*secret)
        LOG_ERROR_RETURN(ENOENT, nullptr, "ALIBABA_CLOUD_ACCESS_KEY_ID and "
                         "ALIBABA_CLOUD_ACCESS_KEY_SECRET must be set");
    return new EnvProvider();
}

CredentialProvider* new_instance_ram_role_credential_provider(std::string_view role_name) {
    if (!role_name.empty() && !valid_role_name(role_name))
        LOG_ERROR_RETURN(EINVAL, nullptr, "invalid instance RAM role name");
    return new EcsRamRoleProvider(role_name);
}

CredentialProvider* new_uri_credential_provider(std::string_view uri) {
    std::string target(uri);
    if (target.empty()) {
        auto env = getenv("ALIBABA_CLOUD_CREDENTIALS_URI");
        if (env) target = env;
    }
    if (target.empty())
        LOG_ERROR_RETURN(ENOENT, nullptr, "empty credentials URI");
    return new UriProvider(std::move(target));
}

CredentialProvider* new_default_credential_provider() {
    auto chain = new DefaultProvider();

    auto id = getenv("ALIBABA_CLOUD_ACCESS_KEY_ID");
    if (id && *id) chain->add(new EnvProvider());

    auto disabled = getenv("ALIBABA_CLOUD_ECS_METADATA_DISABLED");
    if (!disabled || estring_view(disabled).icmp("true") != 0)
        chain->add(new EcsRamRoleProvider({}));

    auto uri = getenv("ALIBABA_CLOUD_CREDENTIALS_URI");
    if (uri && *uri) chain->add(new UriProvider(uri));

    if (chain->empty()) {
        delete chain;
        LOG_ERROR_RETURN(ENOENT, nullptr,
                         "no Alibaba Cloud credentials configured");
    }
    return chain;
}

}  // namespace aliyun
}  // namespace photon
