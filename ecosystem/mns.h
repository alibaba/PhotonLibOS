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
#include <photon/common/timeout.h>

#include <cstdint>
#include <string>
#include <vector>

namespace photon {

namespace alicloud {
class CredentialProvider;
}

namespace mns {

// Durations carry their unit in the field name: `_s` for seconds, as the MNS
// API defines them, and `_ms` for milliseconds.
struct QueueAttributes {
    uint32_t visibility_timeout_s = 30;               // [1, 43200]
    uint32_t maximum_message_size = 64 * 1024;        // bytes, [1024, 65536]
    uint32_t message_retention_period_s = 4 * 86400;  // [60, 604800]
    uint32_t delay_s = 0;                             // default delay of new messages, [0, 604800]
    uint32_t polling_wait_s = 0;                      // [0, 30]
};

struct Message {
    std::string id;
    // Opaque token issued by the server to the receiver that currently holds
    // the message. It is the credential proving that receipt for
    // change_message_visibility() and delete_message(). It is valid only until
    // next_visible_time_ms; afterwards the message becomes visible again and
    // the handle is rejected (ReceiptHandleError, reported as EINVAL). A
    // visibility change rotates it, so always use the latest handle returned.
    std::string receipt_handle;
    std::string body;
    uint64_t enqueue_time_ms = 0;
    uint64_t next_visible_time_ms = 0;
    uint64_t first_dequeue_time_ms = 0;
    uint32_t dequeue_count = 0;
};

struct TopicAttributes {
    uint32_t maximum_message_size = 64 * 1024;  // bytes, [1024, 65536]
    bool logging_enabled = false;
};

// Retry policy applied when a subscription's endpoint cannot be reached.
enum class NotifyStrategy {
    BACKOFF_RETRY,
    EXPONENTIAL_DECAY_RETRY,
};

enum class NotifyContentFormat {
    XML,
    JSON,
    SIMPLIFIED,
};

struct SubscriptionAttributes {
    // Delivery target, e.g. an http(s) URL or an existing queue name.
    std::string endpoint;
    // Only messages carrying this tag are delivered; empty matches all.
    // At most 16 characters when non-empty.
    std::string filter_tag;
    NotifyStrategy notify_strategy = NotifyStrategy::BACKOFF_RETRY;
    NotifyContentFormat notify_content_format = NotifyContentFormat::XML;
};

// Filtering and paging for list_* calls.
struct ListOptions {
    std::string_view prefix;  // only names starting with this prefix; empty lists all
    std::string_view marker;  // resume after a previous result's next_marker
    uint32_t max_count = 0;   // entries per page; 0 uses the server default
};

struct ListResult {
    std::vector<std::string> names;  // resource names (last segment of the URLs)
    std::string next_marker;         // empty when there are no more pages
};

class Client : public Object {
public:
    // `queue` is the queue name, not a URL. Every operation accepts a
    // per-call `timeout` bounding the HTTP round-trip; the default never
    // times out.

    virtual int create_queue(std::string_view queue,
                             const QueueAttributes& attrs = {},
                             Timeout timeout = {}) = 0;
    virtual int delete_queue(std::string_view queue,
                             Timeout timeout = {}) = 0;
    virtual int get_queue_attributes(std::string_view queue,
                                     QueueAttributes& attrs,
                                     Timeout timeout = {}) = 0;
    // Replaces the queue's attributes with `attrs`.
    virtual int set_queue_attributes(std::string_view queue,
                                     const QueueAttributes& attrs,
                                     Timeout timeout = {}) = 0;
    virtual int list_queues(const ListOptions& options, ListResult& result,
                            Timeout timeout = {}) = 0;

    // `body` is the message text; it is sent literally, so callers that need
    // binary payloads should encode them (e.g. Base64) themselves.
    // `delay_s` keeps the message invisible to receivers for that many seconds
    // [0, 604800]; 0 omits the field, leaving the queue's default delay in
    // effect rather than forcing immediate visibility.
    virtual int send_message(std::string_view queue, std::string_view body,
                             std::string* message_id = nullptr,
                             uint32_t delay_s = 0, Timeout timeout = {}) = 0;

    // Long-polls up to `wait_s` seconds (0 omits the parameter and follows the
    // queue's polling_wait_s) for one message. A `timeout` shorter than
    // `wait_s` is lifted to `wait_s` so the server-side poll can complete.
    // Returns -1 with errno == ENOENT if no message is visible.
    virtual int receive_message(std::string_view queue, Message& msg,
                                uint32_t wait_s = 0,
                                Timeout timeout = {}) = 0;

    // Looks at the next visible message without changing its state, so the
    // returned msg has no receipt handle. Returns -1/ENOENT if none.
    virtual int peek_message(std::string_view queue, Message& msg,
                             Timeout timeout = {}) = 0;

    // Resets the message's invisibility window from now to
    // `visibility_timeout_s` seconds, [1, 43200], so it stays invisible to
    // other receivers for that long. The receipt handle must still be valid;
    // an expired one is reported as EINVAL. On success, msg.receipt_handle and
    // msg.next_visible_time_ms are replaced with the rotated values returned
    // by the server.
    virtual int change_message_visibility(std::string_view queue, Message& msg,
                                          uint32_t visibility_timeout_s,
                                          Timeout timeout = {}) = 0;

    virtual int delete_message(std::string_view queue,
                               std::string_view receipt_handle,
                               Timeout timeout = {}) = 0;

    // Batch variants operate on 1..16 messages per request, as MNS requires;
    // out-of-range sizes are rejected with EINVAL.
    virtual int batch_send_messages(
        std::string_view queue, const std::vector<std::string_view>& bodies,
        std::vector<std::string>* message_ids = nullptr,
        Timeout timeout = {}) = 0;

    // Receives up to `count` messages, replacing the contents of `msgs` with
    // the messages actually returned, which may be fewer than `count` if fewer
    // are visible. Long polling ends as soon as any message arrives, returning
    // whatever is available at that point; it never waits for the batch to
    // fill. Returns -1/ENOENT if no message is visible.
    // `wait_s` and `timeout` are handled as in receive_message().
    virtual int batch_receive_messages(std::string_view queue,
                                       std::vector<Message>& msgs,
                                       uint32_t count, uint32_t wait_s = 0,
                                       Timeout timeout = {}) = 0;

    // Peeks up to `count` messages without changing their state, replacing the
    // contents of `msgs` with however many are visible (possibly fewer than
    // `count`). Returns -1/ENOENT if none is visible.
    virtual int batch_peek_messages(std::string_view queue,
                                    std::vector<Message>& msgs,
                                    uint32_t count, Timeout timeout = {}) = 0;

    // Returns the number of messages actually deleted; handles that failed
    // (e.g. expired) are logged and counted as not deleted. Returns -1 only
    // if the whole request failed.
    virtual int batch_delete_messages(
        std::string_view queue,
        const std::vector<std::string_view>& receipt_handles,
        Timeout timeout = {}) = 0;

    // `topic` and `subscription` are names, not URLs; topic calls take the
    // same per-call `timeout` as queue calls.
    virtual int create_topic(std::string_view topic,
                             const TopicAttributes& attrs = {},
                             Timeout timeout = {}) = 0;
    virtual int delete_topic(std::string_view topic,
                             Timeout timeout = {}) = 0;
    virtual int get_topic_attributes(std::string_view topic,
                                     TopicAttributes& attrs,
                                     Timeout timeout = {}) = 0;
    // Replaces the topic's attributes with `attrs`.
    virtual int set_topic_attributes(std::string_view topic,
                                     const TopicAttributes& attrs,
                                     Timeout timeout = {}) = 0;
    virtual int list_topics(const ListOptions& options, ListResult& result,
                            Timeout timeout = {}) = 0;

    // Subscriptions push messages published to a topic to `attrs.endpoint`;
    // `attrs.filter_tag` narrows delivery to messages carrying that tag.
    virtual int subscribe(std::string_view topic,
                          std::string_view subscription,
                          const SubscriptionAttributes& attrs,
                          Timeout timeout = {}) = 0;
    virtual int unsubscribe(std::string_view topic,
                            std::string_view subscription,
                            Timeout timeout = {}) = 0;
    virtual int get_subscription_attributes(
        std::string_view topic, std::string_view subscription,
        SubscriptionAttributes& attrs, Timeout timeout = {}) = 0;
    // Only the retry strategy can be changed; endpoint, filter tag and content
    // format are fixed when the subscription is created.
    virtual int set_subscription_attributes(
        std::string_view topic, std::string_view subscription,
        NotifyStrategy notify_strategy, Timeout timeout = {}) = 0;
    virtual int list_subscriptions_by_topic(std::string_view topic,
                                            const ListOptions& options,
                                            ListResult& result,
                                            Timeout timeout = {}) = 0;

    // Publishes to a topic; `body` is sent literally like send_message().
    virtual int publish_message(std::string_view topic, std::string_view body,
                                std::string* message_id = nullptr,
                                Timeout timeout = {}) = 0;
};

// Credential providers live in <photon/ecosystem/alicloud_credentials.h> and
// are shared with other Alibaba Cloud clients. On success the returned client
// owns `provider`.
Client* new_mns_client(std::string_view endpoint,
                       alicloud::CredentialProvider* provider);

// `endpoint` is the MNS access point, e.g.
// "https://<account-id>.mns.cn-hangzhou.aliyuncs.com".
Client* new_mns_client(std::string_view endpoint,
                       std::string_view access_key_id,
                       std::string_view access_key_secret,
                       std::string_view security_token = {});

}  // namespace mns
}  // namespace photon
