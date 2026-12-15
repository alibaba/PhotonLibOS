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

#include "mns.h"
#include "xml_escape.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <algorithm>
#include <unordered_map>
#include <utility>

#include <photon/common/alog-stdstring.h>
#include <photon/common/alog.h>
#include <photon/common/checksum/digest.h>
#include <photon/common/estring.h>
#include <photon/ecosystem/alicloud_credentials.h>
#include <photon/ecosystem/simple_dom.h>
#include <photon/net/http/client.h>
#include <photon/net/utils.h>
#include <photon/thread/thread.h>
using namespace std;

namespace photon {
namespace mns {

using alicloud::CredentialProvider;

#define make_ccl estring::make_conditional_cat_list

namespace {

using net::http::Verb;
using net::http::verbstr;
using SimpleDOM::Node;
using HTTP_STACK_OP =
    net::http::Client::OperationOnStack<16 * 1024 - 1>;

constexpr char kMnsVersion[] = "2015-06-06";
constexpr char kXmlHeader[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
constexpr char kXmlNamespace[] = "http://mns.aliyuncs.com/doc/v1/";
constexpr char kContentType[] = "text/xml;charset=utf-8";
constexpr int64_t kMaxResponseSize = 1 << 20;
constexpr size_t kMaxBatchSize = 16;

struct Response {
    int status_code = -1;
    string body;
    string request_id;
};


class MnsClientImpl : public Client {
public:
    using MnsHeaders = vector<pair<string_view, string_view>>;
    MnsClientImpl(string endpoint, CredentialProvider* provider)
        : m_endpoint(std::move(endpoint)), m_credential_provider(provider) {
        m_http = net::http::new_http_client();
    }

    ~MnsClientImpl() override {
        delete m_http;
        delete m_credential_provider;
    }

    estring queue_attributes_xml(const QueueAttributes& attrs) {
        return estring().appends(kXmlHeader,
            "<Queue xmlns=\"",          kXmlNamespace,                    "\">",
            "<VisibilityTimeout>",      attrs.visibility_timeout_s,       "</VisibilityTimeout>",
            "<MaximumMessageSize>",     attrs.maximum_message_size,       "</MaximumMessageSize>",
            "<MessageRetentionPeriod>", attrs.message_retention_period_s, "</MessageRetentionPeriod>",
            "<DelaySeconds>",           attrs.delay_s,                    "</DelaySeconds>",
            "<PollingWaitSeconds>",     attrs.polling_wait_s,             "</PollingWaitSeconds>",
            "</Queue>");
    }

    int create_queue(string_view queue, const QueueAttributes& attrs,
                     Timeout timeout) override {
        auto body = queue_attributes_xml(attrs);
        auto uri = estring().appends("/queues/", queue);
        return call(Verb::PUT, uri, "CreateQueue", body, timeout, nullptr);
    }

    int delete_queue(string_view queue, Timeout timeout) override {
        auto uri = estring().appends("/queues/", queue);
        return call(Verb::DELETE, uri, "DeleteQueue", {}, timeout, nullptr);
    }

    int get_queue_attributes(string_view queue, QueueAttributes& attrs,
                             Timeout timeout) override {
        auto uri = estring().appends("/queues/", queue);
        string body;
        int r = call(Verb::GET, uri, "GetQueueAttributes", {}, timeout, &body);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&body[0], body.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse GetQueueAttributes response");
        auto q = doc["Queue"];
        if (!q || !q["VisibilityTimeout"] || !q["MaximumMessageSize"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected GetQueueAttributes response");
        attrs.visibility_timeout_s = q["VisibilityTimeout"].to_int64_t();
        attrs.maximum_message_size = q["MaximumMessageSize"].to_int64_t();
        attrs.message_retention_period_s = q["MessageRetentionPeriod"].to_int64_t();
        attrs.polling_wait_s = q["PollingWaitSeconds"].to_int64_t();
        attrs.delay_s = q["DelaySeconds"].to_int64_t();
        return 0;
    }

    int set_queue_attributes(string_view queue,
                             const QueueAttributes& attrs,
                             Timeout timeout) override {
        auto body = queue_attributes_xml(attrs);
        auto uri = estring().appends("/queues/", queue, "?metaoverride=true");
        return call(Verb::PUT, uri, "SetQueueAttributes", body, timeout, nullptr);
    }

    int list_queues(const ListOptions& options, ListResult& result,
                    Timeout timeout) override {
        return list_resources("/queues", "ListQueue", "Queues", "Queue",
                              "QueueURL", options, result, timeout);
    }

    int send_message(string_view queue, string_view body,
                     string* message_id, uint32_t delay_s,
                     Timeout timeout) override {
        auto xml = estring().appends(kXmlHeader,
            "<Message xmlns=\"", kXmlNamespace, "\"><MessageBody>",
            xml_escaped{body}, "</MessageBody>",
            make_ccl(delay_s, "<DelaySeconds>", delay_s, "</DelaySeconds>"),
            "</Message>");
        auto uri = estring().appends("/queues/", queue, "/messages");
        string resp;
        int r = call(Verb::POST, uri, "SendMessage", xml, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse SendMessage response");
        auto m = doc["Message"];
        if (!m || !m["MessageId"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected SendMessage response");
        if (message_id) *message_id = m["MessageId"].to_string_view();
        warn_md5_mismatch("SendMessage", body,
                          m["MessageBodyMD5"].to_string_view());
        return 0;
    }

    int receive_message(string_view queue, Message& msg, uint32_t wait_s,
                        Timeout timeout) override {
        timeout = poll_timeout(wait_s, timeout);
        auto uri = estring().appends("/queues/", queue, "/messages");
        if (wait_s) uri.appends("?waitseconds=", wait_s);
        string resp;
        int r = call(Verb::GET, uri, "ReceiveMessage", {}, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse ReceiveMessage response");
        auto m = doc["Message"];
        if (!m || !m["MessageId"] || !m["ReceiptHandle"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected ReceiveMessage response");
        parse_message(m, msg);
        warn_md5_mismatch("ReceiveMessage", msg.body,
                          m["MessageBodyMD5"].to_string_view());
        return 0;
    }

    int peek_message(string_view queue, Message& msg,
                     Timeout timeout) override {
        auto uri = estring().appends("/queues/", queue,
                                     "/messages?peekonly=true");
        string resp;
        int r = call(Verb::GET, uri, "PeekMessage", {}, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse PeekMessage response");
        auto m = doc["Message"];
        if (!m || !m["MessageId"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected PeekMessage response");
        parse_message(m, msg);
        warn_md5_mismatch("PeekMessage", msg.body,
                          m["MessageBodyMD5"].to_string_view());
        return 0;
    }

    int change_message_visibility(string_view queue, Message& msg,
                                  uint32_t visibility_timeout_s,
                                  Timeout timeout) override {
        auto uri = estring().appends("/queues/", queue,
                                     "/messages?ReceiptHandle=",
                                     msg.receipt_handle,
                                     "&VisibilityTimeout=",
                                     visibility_timeout_s);
        string resp;
        int r = call(Verb::PUT, uri, "ChangeMessageVisibility", {}, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse ChangeMessageVisibility response");
        auto cv = doc["ChangeVisibility"];
        if (!cv)
            LOG_ERROR_RETURN(EIO, -1, "unexpected ChangeMessageVisibility response");
        if (cv["ReceiptHandle"])
            msg.receipt_handle = cv["ReceiptHandle"].to_string_view();
        if (cv["NextVisibleTime"])
            msg.next_visible_time_ms = cv["NextVisibleTime"].to_int64_t();
        return 0;
    }

    int delete_message(string_view queue,
                       string_view receipt_handle,
                       Timeout timeout) override {
        auto uri = estring().appends("/queues/", queue, "/messages?ReceiptHandle=", receipt_handle);
        return call(Verb::DELETE, uri, "DeleteMessage", {}, timeout, nullptr);
    }

    estring batch_xml_build(string_view ba, string_view bb,
                const vector<string_view>& items,
                string_view eb, string_view ea) {
        estring xml;
        xml.appends(kXmlHeader, ba, kXmlNamespace, "\">");
        for (auto x : items)
            xml.appends(bb, xml_escaped{x}, eb);
        xml.appends(ea);
        return xml;
    }

    int batch_send_messages(string_view queue,
                            const vector<string_view>& bodies,
                            vector<string>* message_ids,
                            Timeout timeout) override {
        if (bodies.empty() || bodies.size() > kMaxBatchSize)
            LOG_ERROR_RETURN(EINVAL, -1, "invalid batch size `", bodies.size());
        auto xml = batch_xml_build("<Messages xmlns=\"",
            "<Message><MessageBody>", bodies, "</MessageBody></Message>",
            "</Messages>");
        auto uri = estring().appends("/queues/", queue, "/messages");
        string resp;
        int r = call(Verb::POST, uri, "BatchSendMessage", xml, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse BatchSendMessage response");
        auto root = doc["Messages"];
        if (!root)
            LOG_ERROR_RETURN(EIO, -1, "unexpected BatchSendMessage response");

        if (message_ids) {
            message_ids->clear();
            message_ids->reserve(bodies.size());
        }
        vector<string_view> md5s;
        md5s.reserve(bodies.size());
        for (auto m : root.enumerable_children("Message")) {
            auto id = m["MessageId"].to_string_view();
            if (id.empty())
                LOG_ERROR_RETURN(EIO, -1, "unexpected BatchSendMessage response");
            if (message_ids) message_ids->emplace_back(id);
            md5s.push_back(m["MessageBodyMD5"].to_string_view());
        }
        if (md5s.size() != bodies.size())
            LOG_ERROR_RETURN(EIO, -1, "BatchSendMessage returned ` ids for ` bodies", md5s.size(), bodies.size());
        for (size_t i = 0; i < bodies.size(); i++)
            warn_md5_mismatch("BatchSendMessage", bodies[i], md5s[i]);
        return 0;
    }

    int batch_receive_messages(string_view queue,
                               vector<Message>& msgs, uint32_t count,
                               uint32_t wait_s, Timeout timeout) override {
        if (count == 0 || count > kMaxBatchSize)
            LOG_ERROR_RETURN(EINVAL, -1, "invalid batch count `", count);
        timeout = poll_timeout(wait_s, timeout);
        auto uri = estring().appends("/queues/", queue,
                                     "/messages?numOfMessages=", count);
        if (wait_s) uri.appends("&waitseconds=", wait_s);
        string resp;
        int r = call(Verb::GET, uri, "BatchReceiveMessage", {}, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse BatchReceiveMessage response");
        auto root = doc["Messages"];
        if (!root)
            LOG_ERROR_RETURN(EIO, -1, "unexpected BatchReceiveMessage response");
        msgs.clear();
        for (auto m : root.enumerable_children("Message")) {
            if (!m["MessageId"] || !m["ReceiptHandle"])
                LOG_ERROR_RETURN(EIO, -1, "unexpected BatchReceiveMessage response");
            msgs.emplace_back();
            auto& msg = msgs.back();
            parse_message(m, msg);
            warn_md5_mismatch("BatchReceiveMessage", msg.body,
                              m["MessageBodyMD5"].to_string_view());
        }
        return 0;
    }

    int batch_peek_messages(string_view queue, vector<Message>& msgs,
                            uint32_t count, Timeout timeout) override {
        if (count == 0 || count > kMaxBatchSize)
            LOG_ERROR_RETURN(EINVAL, -1, "invalid batch count `", count);
        auto uri = estring().appends("/queues/", queue, "/messages?peekonly=true&numOfMessages=", count);
        string resp;
        int r = call(Verb::GET, uri, "BatchPeekMessage", {}, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse BatchPeekMessage response");
        auto root = doc["Messages"];
        if (!root)
            LOG_ERROR_RETURN(EIO, -1, "unexpected BatchPeekMessage response");
        msgs.clear();
        for (auto m : root.enumerable_children("Message")) {
            if (!m["MessageId"])
                LOG_ERROR_RETURN(EIO, -1, "unexpected BatchPeekMessage response");
            msgs.emplace_back();
            auto& msg = msgs.back();
            parse_message(m, msg);
            warn_md5_mismatch("BatchPeekMessage", msg.body,
                              m["MessageBodyMD5"].to_string_view());
        }
        return 0;
    }

    int batch_delete_messages(
        string_view queue,
        const vector<string_view>& receipt_handles,
        Timeout timeout) override {
        if (receipt_handles.empty() || receipt_handles.size() > kMaxBatchSize)
            LOG_ERROR_RETURN(EINVAL, -1, "invalid batch size `", receipt_handles.size());

        auto xml = batch_xml_build("<ReceiptHandles xmlns=\"",
            "<ReceiptHandle>", receipt_handles, "</ReceiptHandle>",
            "</ReceiptHandles>");
        auto uri = estring().appends("/queues/", queue, "/messages");
        Response resp;
        if (perform(Verb::DELETE, uri, "BatchDeleteMessage", xml, timeout, resp) < 0)
            return -1;
        if (resp.status_code >= 200 && resp.status_code < 300)
            return (int)receipt_handles.size();

        // Partial failure: the reply is a 404 carrying per-handle errors.
        auto doc = SimpleDOM::parse(&resp.body[0], resp.body.size(), SimpleDOM::DOC_XML);
        auto errors = doc["Errors"];
        if (errors) {
            size_t failed = 0;
            for (auto e : errors.enumerable_children("Error")) {
                failed++;
                LOG_WARN("MNS BatchDeleteMessage failed, receipt `, code `, message `", e["ReceiptHandle"].to_string_view(),
                         e["ErrorCode"].to_string_view(), e["ErrorMessage"].to_string_view());
            }
            if (failed && failed <= receipt_handles.size()) {
                size_t deleted = receipt_handles.size() - failed;
                LOG_WARN("MNS BatchDeleteMessage deleted ` of ` messages", deleted, receipt_handles.size());
                return (int)deleted;
            }
        }
        return check_response(resp, "BatchDeleteMessage", doc);
    }

    int create_topic(string_view topic, const TopicAttributes& attrs,
                     Timeout timeout) override {
        auto body = estring().appends(
            kXmlHeader, "<Topic xmlns=\"", kXmlNamespace, "\">",
            "<MaximumMessageSize>", attrs.maximum_message_size,
            "</MaximumMessageSize>", "<LoggingEnabled>",
            attrs.logging_enabled ? "true" : "false", "</LoggingEnabled>",
            "</Topic>");
        auto uri = estring().appends("/topics/", topic);
        return call(Verb::PUT, uri, "CreateTopic", body, timeout, nullptr);
    }

    int delete_topic(string_view topic, Timeout timeout) override {
        auto uri = estring().appends("/topics/", topic);
        return call(Verb::DELETE, uri, "DeleteTopic", {}, timeout, nullptr);
    }

    int get_topic_attributes(string_view topic, TopicAttributes& attrs,
                             Timeout timeout) override {
        auto uri = estring().appends("/topics/", topic);
        string body;
        int r = call(Verb::GET, uri, "GetTopicAttributes", {}, timeout, &body);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&body[0], body.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse GetTopicAttributes response");
        auto t = doc["Topic"];
        if (!t || !t["MaximumMessageSize"] || !t["LoggingEnabled"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected GetTopicAttributes response");
        attrs.maximum_message_size = t["MaximumMessageSize"].to_int64_t();
        auto logging = t["LoggingEnabled"].to_string_view();
        attrs.logging_enabled = logging.icmp("true") == 0;
        return 0;
    }

    int set_topic_attributes(string_view topic,
                             const TopicAttributes& attrs,
                             Timeout timeout) override {
        auto body = estring().appends(kXmlHeader,
            "<Topic xmlns=\"", kXmlNamespace, "\">",
            "<MaximumMessageSize>", attrs.maximum_message_size, "</MaximumMessageSize>",
            "<LoggingEnabled>", attrs.logging_enabled ? "true" : "false", "</LoggingEnabled>",
            "</Topic>");
        auto uri = estring().appends("/topics/", topic, "?metaoverride=true");
        return call(Verb::PUT, uri, "SetTopicAttributes", body, timeout, nullptr);
    }

    int list_topics(const ListOptions& options, ListResult& result,
                    Timeout timeout) override {
        return list_resources("/topics", "ListTopic", "Topics", "Topic",
                              "TopicURL", options, result, timeout);
    }

    int subscribe(string_view topic, string_view subscription,
                  const SubscriptionAttributes& attrs,
                  Timeout timeout) override {
        auto xml = estring().appends(kXmlHeader,
            "<Subscription xmlns=\"", kXmlNamespace, "\">",
            "<Endpoint>", xml_escaped{attrs.endpoint}, "</Endpoint>",
            "<NotifyStrategy>", notify_strategy_str(attrs.notify_strategy), "</NotifyStrategy>",
            "<NotifyContentFormat>", notify_content_format_str(attrs.notify_content_format), "</NotifyContentFormat>",
            make_ccl(!attrs.filter_tag.empty(), "<FilterTag>", xml_escaped{attrs.filter_tag}, "</FilterTag>"),
            "</Subscription>");
        auto uri = estring().appends("/topics/", topic, "/subscriptions/", subscription);
        return call(Verb::PUT, uri, "Subscribe", xml, timeout, nullptr);
    }

    int unsubscribe(string_view topic, string_view subscription,
                    Timeout timeout) override {
        auto uri = estring().appends("/topics/", topic, "/subscriptions/", subscription);
        return call(Verb::DELETE, uri, "Unsubscribe", {}, timeout, nullptr);
    }

    int get_subscription_attributes(string_view topic,
                                    string_view subscription,
                                    SubscriptionAttributes& attrs,
                                    Timeout timeout) override {
        auto uri = estring().appends("/topics/", topic, "/subscriptions/", subscription);
        string body;
        int r = call(Verb::GET, uri, "GetSubscriptionAttributes", {}, timeout, &body);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&body[0], body.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse GetSubscriptionAttributes response");
        auto s = doc["Subscription"];
        if (!s || !s["Endpoint"] || !s["NotifyStrategy"] || !s["NotifyContentFormat"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected GetSubscriptionAttributes response");
        attrs.endpoint = s["Endpoint"].to_string_view();
        attrs.filter_tag = s["FilterTag"].to_string_view();
        auto strategy = s["NotifyStrategy"].to_string_view();
        if (!parse_notify_strategy(strategy, attrs.notify_strategy))
            LOG_ERROR_RETURN(EIO, -1, "unknown notify strategy `", strategy);
        auto format = s["NotifyContentFormat"].to_string_view();
        if (!parse_notify_content_format(format, attrs.notify_content_format))
            LOG_ERROR_RETURN(EIO, -1, "unknown notify content format `", format);
        return 0;
    }

    int set_subscription_attributes(string_view topic,
                                    string_view subscription,
                                    NotifyStrategy strategy,
                                    Timeout timeout) override {
        auto xml = estring().appends(kXmlHeader,
            "<Subscription xmlns=\"", kXmlNamespace, "\">",
            "<NotifyStrategy>", notify_strategy_str(strategy),
            "</NotifyStrategy></Subscription>");
        auto uri = estring().appends("/topics/", topic, "/subscriptions/",
                                     subscription, "?metaoverride=true");
        return call(Verb::PUT, uri, "SetSubscriptionAttributes", xml, timeout, nullptr);
    }

    int list_subscriptions_by_topic(string_view topic,
                                    const ListOptions& options,
                                    ListResult& result,
                                    Timeout timeout) override {
        auto uri = estring().appends("/topics/", topic, "/subscriptions");
        return list_resources(uri, "ListSubscriptionByTopic", "Subscriptions",
                "Subscription", "SubscriptionURL", options, result, timeout);
    }

    int publish_message(string_view topic, string_view body,
                        string* message_id, Timeout timeout) override {
        auto xml = estring().appends(kXmlHeader, "<Message xmlns=\"",
                                         kXmlNamespace, "\"><MessageBody>",
                                         xml_escaped{body},
                                         "</MessageBody></Message>");
        auto uri = estring().appends("/topics/", topic, "/messages");
        string resp;
        int r = call(Verb::POST, uri, "PublishMessage", xml, timeout, &resp);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&resp[0], resp.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse PublishMessage response");
        auto m = doc["Message"];
        if (!m || !m["MessageId"])
            LOG_ERROR_RETURN(EIO, -1, "unexpected PublishMessage response");
        if (message_id) *message_id = m["MessageId"].to_string_view();
        warn_md5_mismatch("PublishMessage", body,
                          m["MessageBodyMD5"].to_string_view());
        return 0;
    }

private:
    void md5_hex(string_view data, char buf[MD5_DIGEST_LENGTH * 2]) {
        unsigned char digest[MD5_DIGEST_LENGTH];
        md5 hash(data);
        hash.finalize(digest);
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < MD5_DIGEST_LENGTH; i++) {
            buf[i * 2] = hex[digest[i] >> 4];
            buf[i * 2 + 1] = hex[digest[i] & 0xf];
        }
    }

    int errno_from_code(string_view code) {
        static const unordered_map<string_view, int> codes = {
            {"QueueNotExist", ENOENT},
            {"MessageNotExist", ENOENT},
            {"TopicNotExist", ENOENT},
            {"SubscriptionNotExist", ENOENT},
            {"QueueAlreadyExist", EEXIST},
            {"TopicAlreadyExist", EEXIST},
            {"SubscriptionAlreadyExist", EEXIST},
            {"AccessDenied", EACCES},
            {"AccessIDAuthError", EACCES},
            {"SignatureDoesNotMatch", EACCES},
            {"InvalidAccessKeyId", EACCES},
            {"InvalidArgument", EINVAL},
            {"MalformedXML", EINVAL},
            {"ReceiptHandleError", EINVAL},
            {"Throttling", EBUSY},
            {"ServiceUnavailable", EBUSY},
        };
        auto it = codes.find(code);
        return it != codes.end() ? it->second : EIO;
    }

    string_view notify_strategy_str(NotifyStrategy strategy) {
        switch (strategy) {
            case NotifyStrategy::BACKOFF_RETRY: return "BACKOFF_RETRY";
            case NotifyStrategy::EXPONENTIAL_DECAY_RETRY:
                return "EXPONENTIAL_DECAY_RETRY";
        }
        return "BACKOFF_RETRY";
    }

    string_view notify_content_format_str(NotifyContentFormat format) {
        switch (format) {
            case NotifyContentFormat::XML: return "XML";
            case NotifyContentFormat::JSON: return "JSON";
            case NotifyContentFormat::SIMPLIFIED: return "SIMPLIFIED";
        }
        return "XML";
    }

    bool parse_notify_strategy(string_view text,
                               NotifyStrategy& strategy) {
        if (text == "BACKOFF_RETRY")
            strategy = NotifyStrategy::BACKOFF_RETRY;
        else if (text == "EXPONENTIAL_DECAY_RETRY")
            strategy = NotifyStrategy::EXPONENTIAL_DECAY_RETRY;
        else
            return false;
        return true;
    }

    bool parse_notify_content_format(string_view text,
                                     NotifyContentFormat& format) {
        if (text == "XML")
            format = NotifyContentFormat::XML;
        else if (text == "JSON")
            format = NotifyContentFormat::JSON;
        else if (text == "SIMPLIFIED")
            format = NotifyContentFormat::SIMPLIFIED;
        else
            return false;
        return true;
    }

    void http_date(char* buf, size_t size) {
        time_t now = time(nullptr);
        struct tm tm {};
        gmtime_r(&now, &tm);
        strftime(buf, size, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    }

    int read_body(HTTP_STACK_OP& op, string& body) {
        auto len = op.resp.headers.content_length();
        if (len < 0 || len > kMaxResponseSize)
            LOG_ERROR_RETURN(EIO, -1, "invalid response body length `", len);
        body.resize(len);
        if (len > 0) {
            auto rd = op.resp.read(&body[0], len);
            if (rd != (ssize_t)len)
                LOG_ERROR_RETURN(EIO, -1, "failed to read response body, ` / `", rd, len);
        }
        return 0;
    }

    // The HTTP operation timeout must outlast the server-side long poll, so a
    // shorter one is lifted to wait_s instead of being rejected.
    Timeout poll_timeout(uint32_t wait_s, Timeout timeout) {
        auto min_us = ((uint64_t)wait_s + 1) * 1000000ULL;
        if (timeout.timeout() < min_us) return Timeout(min_us);
        return timeout;
    }

    int check_response(Response& resp, string_view action,
                       const Node& doc) {
        auto err = doc["Error"];
        if (err) {
            auto code = err["Code"].to_string_view();
            LOG_ERROR("MNS ` failed, http `, code `, message `, request_id `", action, resp.status_code, code, err["Message"].to_string_view(), resp.request_id);
            errno = errno_from_code(code);
            return -1;
        }
        errno = resp.status_code == 404 ? ENOENT : EIO;
        LOG_ERROR("MNS ` failed, http `, request_id `", action, resp.status_code, resp.request_id);
        return -1;
    }

    int check_response(Response& resp, string_view action) {
        if (resp.status_code >= 200 && resp.status_code < 300) return 0;
        return check_response(resp, action,
            SimpleDOM::parse(&resp.body[0], resp.body.size(), SimpleDOM::DOC_XML));
    }

    void warn_md5_mismatch(string_view action, string_view body,
                           string_view expected) {
        if (expected.empty()) return;
        char buf[MD5_DIGEST_LENGTH * 2];
        md5_hex(body, buf);
        estring_view actual(buf, sizeof(buf));
        if (actual.icmp(expected) != 0)
            LOG_WARN("MNS ` body md5 mismatch, expected `, actual `", action, expected, actual);
    }

    void parse_message(const Node& m, Message& msg) {
        msg.id = m["MessageId"].to_string_view();
        msg.receipt_handle = m["ReceiptHandle"].to_string_view();
        msg.body = m["MessageBody"].to_string_view();
        msg.enqueue_time_ms = m["EnqueueTime"].to_int64_t();
        msg.next_visible_time_ms = m["NextVisibleTime"].to_int64_t();
        msg.first_dequeue_time_ms = m["FirstDequeueTime"].to_int64_t();
        msg.dequeue_count = m["DequeueCount"].to_int64_t();
    }

    int list_resources(string_view uri, string_view action,
                       SimpleDOM::str root_tag, SimpleDOM::str item_tag,
                       SimpleDOM::str url_tag, const ListOptions& options,
                       ListResult& result, Timeout timeout) {
        MnsHeaders extra_headers;
        char ret_number[32];
        if (!options.marker.empty())
            extra_headers.emplace_back("x-mns-marker", options.marker);
        if (!options.prefix.empty())
            extra_headers.emplace_back("x-mns-prefix", options.prefix);
        if (options.max_count) {
            snprintf(ret_number, sizeof(ret_number), "%u", options.max_count);
            extra_headers.emplace_back("x-mns-ret-number", string_view(ret_number));
        }
        string body;
        int r = call(Verb::GET, uri, action, {}, timeout, &body, &extra_headers);
        if (r < 0) return r;
        auto doc = SimpleDOM::parse(&body[0], body.size(), SimpleDOM::DOC_XML);
        if (!doc)
            LOG_ERROR_RETURN(EIO, -1, "failed to parse ` response", action);
        auto root = doc[root_tag];
        if (!root)
            LOG_ERROR_RETURN(EIO, -1, "unexpected ` response", action);
        result.names.clear();
        for (auto item : root.enumerable_children(item_tag)) {
            string_view url = item[url_tag].to_string_view();
            auto pos = url.rfind('/');
            if (pos != string_view::npos) url = url.substr(pos + 1);
            if (url.empty())
                LOG_ERROR_RETURN(EIO, -1, "unexpected ` response", action);
            result.names.emplace_back(url);
        }
        result.next_marker = root["NextMarker"].to_string_view();
        return 0;
    }

    // `uri` is both the request target and the CanonicalizedResource to sign.
    // Returns -1 only when the transport itself fails; `resp` carries the
    // status and the body of an HTTP error reply otherwise.
    int perform(Verb verb, string_view uri, string_view action,
                string_view body, Timeout timeout, Response& resp,
                const MnsHeaders* extra_headers = nullptr) {
        auto cred = m_credential_provider->get_credentials();
        if (!cred) {
            LOG_ERROR("MNS ` failed, cannot get credentials", action);
            return -1;
        }

        auto url = estring().appends(m_endpoint, uri);
        HTTP_STACK_OP op(m_http, verb, url);
        op.timeout = timeout;

        char date[64];
        http_date(date, sizeof(date));
        op.req.headers.insert("Date", date);

        if (extra_headers) {
            auto less = [](const auto& a, const auto& b) { return a.first < b.first; };
            assert(is_sorted(extra_headers->begin(), extra_headers->end(), less));
            assert(extra_headers->empty() || extra_headers->back().first < "x-mns-version");
            for (auto& h : *extra_headers)
                op.req.headers.insert(h.first, h.second);
        }
        op.req.headers.insert("x-mns-version", kMnsVersion);

        string_view content_type;
        if (!body.empty()) {
            content_type = kContentType;
            op.req.headers.insert("Content-Type", content_type);
            op.set_body(body.data(), body.size());
        }

        auto string_to_sign = estring().appends(
            verbstr[verb], "\n", "", "\n", content_type, "\n", date, "\n");
        if (extra_headers)
            for (auto& h : *extra_headers)
                string_to_sign.appends(h.first, ":", h.second, "\n");
        string_to_sign.appends("x-mns-version", ":", kMnsVersion, "\n");
        string_to_sign.appends(uri);
        string signature;
        net::Base64Encode(HMAC_SHA1(cred->accessKeySecret, string_to_sign), signature);
        op.req.headers.insert("Authorization",
            estring().appends("MNS ", cred->accessKeyId, ":", signature));
        if (!cred->securityToken.empty())
            op.req.headers.insert("security-token", cred->securityToken);

        op.call();
        resp.status_code = op.status_code;
        auto request_id = op.resp.headers["x-mns-request-id"];
        if (!request_id.empty())
            resp.request_id.assign(request_id.data(), request_id.size());
        if (resp.status_code < 0) {
            int e = errno ? errno : EIO;
            if (e != ETIMEDOUT) e = EIO;
            errno = e;
            LOG_ERROR("MNS ` failed, http connection error `", action, ERRNO(e));
            return -1;
        }
        if (read_body(op, resp.body) < 0) {
            if (resp.status_code / 100 == 2) return -1;
            resp.body.clear();
        }
        return 0;
    }

    int call(Verb verb, string_view uri, string_view action,
             string_view body, Timeout timeout, string* resp_body,
             const MnsHeaders* extra_headers = nullptr) {
        Response resp;
        if (perform(verb, uri, action, body, timeout, resp, extra_headers) < 0)
            return -1;
        if (check_response(resp, action) < 0) return -1;
        if (resp_body) *resp_body = std::move(resp.body);
        return 0;
    }

    string m_endpoint;
    CredentialProvider* m_credential_provider = nullptr;
    net::http::Client* m_http = nullptr;
};

static bool normalize_endpoint(string_view endpoint, string& ep) {
    while (!endpoint.empty() && endpoint.back() == '/')
        endpoint.remove_suffix(1);
    if (endpoint.empty()) {
        errno = EINVAL;
        return false;
    }
    ep = endpoint;
    estring_view ev(ep);
    if (!ev.istarts_with("http://") && !ev.istarts_with("https://"))
        ep = estring().appends("https://", ep);
    return true;
}

}  // namespace

Client* new_mns_client(string_view endpoint,
                       CredentialProvider* provider) {
    if (!provider)
        LOG_ERROR_RETURN(EINVAL, nullptr, "null MNS credential provider");
    string ep;
    if (!normalize_endpoint(endpoint, ep))
        LOG_ERROR_RETURN(EINVAL, nullptr, "empty MNS endpoint");
    return new MnsClientImpl(std::move(ep), provider);
}

Client* new_mns_client(string_view endpoint,
                       string_view access_key_id,
                       string_view access_key_secret,
                       string_view security_token) {
    string ep;
    if (!normalize_endpoint(endpoint, ep))
        LOG_ERROR_RETURN(EINVAL, nullptr, "empty MNS endpoint");
    auto provider = alicloud::new_static_credential_provider(
        access_key_id, access_key_secret, security_token);
    if (!provider) return nullptr;
    return new MnsClientImpl(std::move(ep), provider);
}

}  // namespace mns
}  // namespace photon
