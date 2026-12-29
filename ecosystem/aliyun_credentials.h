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

#pragma once
#include <photon/common/object.h>
#include <photon/common/string_view.h>

#include <string>

namespace photon {
namespace aliyun {

// A long-term AK/SK pair, or an STS pair plus a security token.
struct CredentialParameters {
    std::string accessKeyId;
    std::string accessKeySecret;
    std::string securityToken;  // empty for long-term credentials
};

class CredentialProvider : public Object {
public:
    // May be called concurrently from different vCPUs; built-in providers are
    // thread-safe and refresh temporary credentials on expiry. Returns the
    // current credentials, or nullptr on failure with errno set. The
    // credentials are provider-owned and stay valid until the provider
    // refreshes them; callers must copy what they need immediately and must
    // not keep the pointer across calls.
    virtual const CredentialParameters* get_credentials() = 0;
};

// Explicit credentials, long-term or STS. Returns nullptr/EINVAL if either the
// access key id or the secret is empty.
CredentialProvider* new_static_credential_provider(
    std::string_view access_key_id, std::string_view access_key_secret,
    std::string_view security_token = {});

// Credentials from ALIBABA_CLOUD_ACCESS_KEY_ID, ALIBABA_CLOUD_ACCESS_KEY_SECRET
// and optionally ALIBABA_CLOUD_SECURITY_TOKEN. Returns nullptr/ENOENT if the
// environment does not provide the id and secret.
CredentialProvider* new_env_credential_provider();

// Temporary credentials from the ECS instance RAM role, refreshed before they
// expire. An empty `role_name` takes ALIBABA_CLOUD_ECS_METADATA when set, or
// else discovers the role from the metadata service.
CredentialProvider* new_instance_ram_role_credential_provider(
    std::string_view role_name = {});

// Temporary credentials fetched with a GET request to `uri`, whose JSON reply
// has the same shape as the instance metadata reply. An empty `uri` falls back
// to ALIBABA_CLOUD_CREDENTIALS_URI. Returns nullptr/ENOENT if neither is set.
CredentialProvider* new_uri_credential_provider(std::string_view uri = {});

// The default discovery chain, tried in order: environment variables, ECS
// instance RAM role (unless ALIBABA_CLOUD_ECS_METADATA_DISABLED is "true"),
// then ALIBABA_CLOUD_CREDENTIALS_URI. The last successful provider is tried
// first on the next call. Returns nullptr/ENOENT if none is configured.
CredentialProvider* new_default_credential_provider();

}  // namespace aliyun
}  // namespace photon
