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

#include "../mns.h"

#include <errno.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include <photon/common/checksum/digest.h>
#include <photon/common/estring.h>
#include <photon/net/http/server.h>
#include <photon/net/socket.h>
#include <photon/net/utils.h>
#include <photon/photon.h>
#include <photon/thread/thread.h>
#include "../../test/gtest.h"

using namespace photon;
using namespace photon::aliyun;
using namespace photon::net;
using photon::net::http::HTTPHandler;
using photon::net::http::HTTPServer;
using photon::net::http::Request;
using photon::net::http::Response;
using photon::net::http::Verb;
using photon::net::http::new_http_server;

namespace {

struct CapturedRequest {
    Verb verb = Verb::UNKNOWN;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::string header(std::string_view name) const {
        for (auto& h : headers) {
            if (estring_view(h.first).icmp(name) == 0)
                return h.second;
        }
        return {};
    }
};

struct MockReply {
    int status = 200;
    std::string body;
};

class MockMnsHandler : public HTTPHandler {
public:
    int handle_request(Request& req, Response& resp,
                       std::string_view) override {
        CapturedRequest captured;
        captured.verb = req.verb();
        captured.target.assign(req.target().data(), req.target().size());
        for (auto h : req.headers)
            captured.headers.emplace_back(std::string(h.first),
                                          std::string(h.second));
        char buf[4096];
        ssize_t n;
        while ((n = req.read(buf, sizeof(buf))) > 0)
            captured.body.append(buf, (size_t)n);

        MockReply r;
        {
            SCOPED_LOCK(mutex);
            last = std::move(captured);
            requests++;
            r = reply;
        }
        resp.set_result(r.status);
        resp.headers.content_length(r.body.size());
        if (!r.body.empty())
            resp.write(r.body.data(), r.body.size());
        return 0;
    }

    MockReply reply;
    CapturedRequest last;
    int requests = 0;
    photon::mutex mutex;
};

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return s;
}

std::string method_string(Verb verb) {
    switch (verb) {
        case Verb::DELETE: return "DELETE";
        case Verb::GET: return "GET";
        case Verb::HEAD: return "HEAD";
        case Verb::POST: return "POST";
        case Verb::PUT: return "PUT";
        default: return "UNKNOWN";
    }
}

std::string expected_authorization(const CapturedRequest& req,
                                   std::string_view access_key_id,
                                   std::string_view access_key_secret) {
    std::map<std::string, std::string> mns_headers;
    for (auto& h : req.headers) {
        auto name = lower_ascii(h.first);
        if (name.compare(0, 6, "x-mns-") == 0)
            mns_headers[name] = h.second;
    }
    std::string string_to_sign = method_string(req.verb);
    string_to_sign += "\n\n";
    string_to_sign += req.header("Content-Type");
    string_to_sign += "\n";
    string_to_sign += req.header("Date");
    string_to_sign += "\n";
    for (auto& h : mns_headers) {
        string_to_sign += h.first;
        string_to_sign += ":";
        string_to_sign += h.second;
        string_to_sign += "\n";
    }
    string_to_sign += req.target;
    std::string signature;
    net::Base64Encode(HMAC_SHA1(access_key_secret, string_to_sign), signature);
    return estring().appends("MNS ", access_key_id, ":", signature);
}

constexpr char kAk[] = "test-ak";
constexpr char kSk[] = "test-sk";
constexpr char kToken[] = "test-token";
constexpr char kXmlHead[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
constexpr char kXmlNs[] = "http://mns.aliyuncs.com/doc/v1/";

Timeout test_timeout() { return Timeout(5ULL * 1000 * 1000); }

class MnsTest : public ::testing::Test {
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

    std::string endpoint() const {
        return estring().appends("http://127.0.0.1:", tcp->getsockname().port);
    }

    Client* new_client() const {
        return new_mns_client(endpoint(), kAk, kSk, kToken);
    }

    CapturedRequest last_request() {
        SCOPED_LOCK(handler.mutex);
        return handler.last;
    }

    MockMnsHandler handler;
    ISocketServer* tcp = nullptr;
    HTTPServer* http = nullptr;
};

}  // namespace

TEST_F(MnsTest, CreateQueueBuildsXmlAndSignsRequest) {
    handler.reply = {201, ""};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    QueueAttributes attrs;
    attrs.visibility_timeout_s = 45;
    attrs.maximum_message_size = 4096;
    attrs.message_retention_period_s = 3600;
    attrs.delay_s = 10;
    attrs.polling_wait_s = 5;
    ASSERT_EQ(client->create_queue("q1", attrs, test_timeout()), 0);

    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::PUT);
    EXPECT_EQ(req.target, "/queues/q1");
    EXPECT_EQ(req.body, estring().appends(
        kXmlHead, "<Queue xmlns=\"", kXmlNs, "\">",
        "<VisibilityTimeout>45</VisibilityTimeout>",
        "<MaximumMessageSize>4096</MaximumMessageSize>",
        "<MessageRetentionPeriod>3600</MessageRetentionPeriod>",
        "<DelaySeconds>10</DelaySeconds>",
        "<PollingWaitSeconds>5</PollingWaitSeconds></Queue>"));
    EXPECT_EQ(req.header("x-mns-version"), "2015-06-06");
    EXPECT_EQ(req.header("Content-Type"), "text/xml;charset=utf-8");
    EXPECT_EQ(req.header("security-token"), kToken);
    EXPECT_EQ(req.header("Authorization"),
              expected_authorization(req, kAk, kSk));
}

TEST_F(MnsTest, ListQueuesUsesSortedHeadersAndParsesResult) {
    handler.reply = {200, estring().appends(
        kXmlHead, "<Queues xmlns=\"", kXmlNs, "\">",
        "<Queue><QueueURL>http://mns.example.com/queues/q1</QueueURL></Queue>",
        "<Queue><QueueURL>http://mns.example.com/queues/q2</QueueURL></Queue>",
        "<NextMarker>next-page</NextMarker></Queues>")};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    ListOptions options;
    options.prefix = "pre";
    options.marker = "mark";
    options.max_count = 7;
    ListResult result;
    ASSERT_EQ(client->list_queues(options, result, test_timeout()), 0);

    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::GET);
    EXPECT_EQ(req.target, "/queues");
    EXPECT_EQ(req.header("x-mns-marker"), "mark");
    EXPECT_EQ(req.header("x-mns-prefix"), "pre");
    EXPECT_EQ(req.header("x-mns-ret-number"), "7");
    EXPECT_EQ(req.header("x-mns-version"), "2015-06-06");
    EXPECT_EQ(req.header("Authorization"),
              expected_authorization(req, kAk, kSk));
    ASSERT_EQ(result.names.size(), 2u);
    EXPECT_EQ(result.names[0], "q1");
    EXPECT_EQ(result.names[1], "q2");
    EXPECT_EQ(result.next_marker, "next-page");
}

TEST_F(MnsTest, SendMessageEscapesBodyAndHandlesOptionalDelay) {
    handler.reply = {200, estring().appends(
        kXmlHead, "<Message xmlns=\"", kXmlNs,
        "\"><MessageId>mid-1</MessageId></Message>")};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    std::string message_id;
    ASSERT_EQ(client->send_message("q1", "a&b<c>\"", &message_id, 30,
                                   test_timeout()), 0);
    EXPECT_EQ(message_id, "mid-1");
    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::POST);
    EXPECT_EQ(req.target, "/queues/q1/messages");
    EXPECT_NE(req.body.find(
        "<MessageBody>a&amp;b&lt;c&gt;&quot;</MessageBody>"),
        std::string::npos);
    EXPECT_NE(req.body.find("<DelaySeconds>30</DelaySeconds>"),
              std::string::npos);

    handler.reply = {200, estring().appends(
        kXmlHead, "<Message xmlns=\"", kXmlNs,
        "\"><MessageId>mid-2</MessageId></Message>")};
    ASSERT_EQ(client->send_message("q1", "plain", &message_id, 0,
                                   test_timeout()), 0);
    EXPECT_EQ(message_id, "mid-2");
    req = last_request();
    EXPECT_NE(req.body.find("<MessageBody>plain</MessageBody>"),
              std::string::npos);
    EXPECT_EQ(req.body.find("<DelaySeconds>"), std::string::npos);
}

TEST_F(MnsTest, ReceivePeekAndChangeVisibility) {
    handler.reply = {200, estring().appends(
        kXmlHead, "<Message xmlns=\"", kXmlNs, "\">",
        "<MessageId>mid</MessageId><ReceiptHandle>rh</ReceiptHandle>",
        "<MessageBody>hello</MessageBody>",
        "<EnqueueTime>1000</EnqueueTime>",
        "<NextVisibleTime>2000</NextVisibleTime>",
        "<FirstDequeueTime>1500</FirstDequeueTime>",
        "<DequeueCount>3</DequeueCount></Message>")};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    Message msg;
    ASSERT_EQ(client->receive_message("q1", msg, 5, test_timeout()), 0);
    EXPECT_EQ(msg.id, "mid");
    EXPECT_EQ(msg.receipt_handle, "rh");
    EXPECT_EQ(msg.body, "hello");
    EXPECT_EQ(msg.enqueue_time_ms, 1000u);
    EXPECT_EQ(msg.next_visible_time_ms, 2000u);
    EXPECT_EQ(msg.first_dequeue_time_ms, 1500u);
    EXPECT_EQ(msg.dequeue_count, 3u);
    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::GET);
    EXPECT_EQ(req.target, "/queues/q1/messages?waitseconds=5");

    handler.reply = {200, estring().appends(
        kXmlHead, "<Message xmlns=\"", kXmlNs, "\">",
        "<MessageId>pid</MessageId><MessageBody>peeked</MessageBody>",
        "<EnqueueTime>10</EnqueueTime></Message>")};
    Message peeked;
    ASSERT_EQ(client->peek_message("q1", peeked, test_timeout()), 0);
    EXPECT_EQ(peeked.id, "pid");
    EXPECT_EQ(peeked.body, "peeked");
    EXPECT_EQ(peeked.receipt_handle, "");
    EXPECT_EQ(peeked.enqueue_time_ms, 10u);
    req = last_request();
    EXPECT_EQ(req.target, "/queues/q1/messages?peekonly=true");

    handler.reply = {200, estring().appends(
        kXmlHead, "<ChangeVisibility xmlns=\"", kXmlNs, "\">",
        "<ReceiptHandle>new-rh</ReceiptHandle>",
        "<NextVisibleTime>5555</NextVisibleTime></ChangeVisibility>")};
    ASSERT_EQ(client->change_message_visibility("q1", msg, 90,
                                                test_timeout()), 0);
    EXPECT_EQ(msg.receipt_handle, "new-rh");
    EXPECT_EQ(msg.next_visible_time_ms, 5555u);
    req = last_request();
    EXPECT_EQ(req.verb, Verb::PUT);
    EXPECT_EQ(req.target,
              "/queues/q1/messages?ReceiptHandle=rh&VisibilityTimeout=90");
}

TEST_F(MnsTest, BatchDeleteHandlesPartialFailure) {
    handler.reply = {404, estring().appends(
        kXmlHead, "<Errors xmlns=\"", kXmlNs, "\">",
        "<Error><ReceiptHandle>h1</ReceiptHandle>",
        "<ErrorCode>ReceiptHandleError</ErrorCode>",
        "<ErrorMessage>bad handle</ErrorMessage></Error></Errors>")};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    std::vector<std::string_view> handles = {"h1", "h2"};
    EXPECT_EQ(client->batch_delete_messages("q1", handles, test_timeout()), 1);
    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::DELETE);
    EXPECT_EQ(req.target, "/queues/q1/messages");
    EXPECT_EQ(req.body, estring().appends(
        kXmlHead, "<ReceiptHandles xmlns=\"", kXmlNs, "\">",
        "<ReceiptHandle>h1</ReceiptHandle>",
        "<ReceiptHandle>h2</ReceiptHandle></ReceiptHandles>"));

    handler.reply = {204, ""};
    EXPECT_EQ(client->batch_delete_messages("q1", handles, test_timeout()), 2);
}

TEST_F(MnsTest, BatchSendAndBatchReceive) {
    handler.reply = {200, estring().appends(
        kXmlHead, "<Messages xmlns=\"", kXmlNs, "\">",
        "<Message><MessageId>i1</MessageId></Message>",
        "<Message><MessageId>i2</MessageId></Message></Messages>")};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    std::vector<std::string_view> bodies = {"one", "two<"};
    std::vector<std::string> ids;
    ASSERT_EQ(client->batch_send_messages("q1", bodies, &ids,
                                          test_timeout()), 0);
    ASSERT_EQ(ids.size(), 2u);
    EXPECT_EQ(ids[0], "i1");
    EXPECT_EQ(ids[1], "i2");
    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::POST);
    EXPECT_EQ(req.target, "/queues/q1/messages");
    EXPECT_EQ(req.body, estring().appends(
        kXmlHead, "<Messages xmlns=\"", kXmlNs, "\">",
        "<Message><MessageBody>one</MessageBody></Message>",
        "<Message><MessageBody>two&lt;</MessageBody></Message></Messages>"));

    handler.reply = {200, estring().appends(
        kXmlHead, "<Messages xmlns=\"", kXmlNs, "\">",
        "<Message><MessageId>r1</MessageId>",
        "<ReceiptHandle>rh1</ReceiptHandle>",
        "<MessageBody>hello</MessageBody></Message></Messages>")};
    std::vector<Message> msgs;
    ASSERT_EQ(client->batch_receive_messages("q1", msgs, 2, 3,
                                             test_timeout()), 0);
    ASSERT_EQ(msgs.size(), 1u);
    EXPECT_EQ(msgs[0].id, "r1");
    EXPECT_EQ(msgs[0].receipt_handle, "rh1");
    EXPECT_EQ(msgs[0].body, "hello");
    req = last_request();
    EXPECT_EQ(req.target,
              "/queues/q1/messages?numOfMessages=2&waitseconds=3");
}

TEST_F(MnsTest, TopicAndSubscriptionRequests) {
    handler.reply = {201, ""};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    TopicAttributes topic_attrs;
    topic_attrs.maximum_message_size = 2048;
    topic_attrs.logging_enabled = true;
    ASSERT_EQ(client->create_topic("t1", topic_attrs, test_timeout()), 0);
    auto req = last_request();
    EXPECT_EQ(req.verb, Verb::PUT);
    EXPECT_EQ(req.target, "/topics/t1");
    EXPECT_EQ(req.body, estring().appends(
        kXmlHead, "<Topic xmlns=\"", kXmlNs, "\">",
        "<MaximumMessageSize>2048</MaximumMessageSize>",
        "<LoggingEnabled>true</LoggingEnabled></Topic>"));

    handler.reply = {200, ""};
    SubscriptionAttributes sub_attrs;
    sub_attrs.endpoint = "http://api.example.com/hook?a=1&b=2";
    sub_attrs.filter_tag = "x<y&z";
    sub_attrs.notify_strategy = NotifyStrategy::EXPONENTIAL_DECAY_RETRY;
    sub_attrs.notify_content_format = NotifyContentFormat::JSON;
    ASSERT_EQ(client->subscribe("t1", "s1", sub_attrs, test_timeout()), 0);
    req = last_request();
    EXPECT_EQ(req.verb, Verb::PUT);
    EXPECT_EQ(req.target, "/topics/t1/subscriptions/s1");
    EXPECT_EQ(req.body, estring().appends(
        kXmlHead, "<Subscription xmlns=\"", kXmlNs, "\">",
        "<Endpoint>http://api.example.com/hook?a=1&amp;b=2</Endpoint>",
        "<NotifyStrategy>EXPONENTIAL_DECAY_RETRY</NotifyStrategy>",
        "<NotifyContentFormat>JSON</NotifyContentFormat>",
        "<FilterTag>x&lt;y&amp;z</FilterTag></Subscription>"));

    sub_attrs.filter_tag.clear();
    ASSERT_EQ(client->subscribe("t1", "s1", sub_attrs, test_timeout()), 0);
    req = last_request();
    EXPECT_EQ(req.body.find("<FilterTag>"), std::string::npos);

    handler.reply = {200, estring().appends(
        kXmlHead, "<Subscription xmlns=\"", kXmlNs, "\">",
        "<Endpoint>e</Endpoint><FilterTag>tag</FilterTag>",
        "<NotifyStrategy>BACKOFF_RETRY</NotifyStrategy>",
        "<NotifyContentFormat>XML</NotifyContentFormat></Subscription>")};
    SubscriptionAttributes parsed;
    ASSERT_EQ(client->get_subscription_attributes("t1", "s1", parsed,
                                                  test_timeout()), 0);
    EXPECT_EQ(parsed.endpoint, "e");
    EXPECT_EQ(parsed.filter_tag, "tag");
    EXPECT_EQ(parsed.notify_strategy, NotifyStrategy::BACKOFF_RETRY);
    EXPECT_EQ(parsed.notify_content_format, NotifyContentFormat::XML);
}

TEST_F(MnsTest, ErrorMappingAndEndpointNormalization) {
    handler.reply = {404, estring().appends(
        kXmlHead, "<Error xmlns=\"", kXmlNs, "\">",
        "<Code>QueueNotExist</Code><Message>missing</Message></Error>")};
    auto client = new_client();
    ASSERT_NE(client, nullptr);
    DEFER(delete client);

    errno = 0;
    EXPECT_EQ(client->delete_queue("missing", test_timeout()), -1);
    EXPECT_EQ(errno, ENOENT);

    errno = 0;
    EXPECT_EQ(client->batch_send_messages("q1", {}, nullptr, test_timeout()), -1);
    EXPECT_EQ(errno, EINVAL);

    handler.reply = {200, ""};
    auto normalized = new_mns_client(endpoint() + "///", kAk, kSk, kToken);
    ASSERT_NE(normalized, nullptr);
    DEFER(delete normalized);
    ASSERT_EQ(normalized->delete_queue("q1", test_timeout()), 0);
    auto req = last_request();
    EXPECT_EQ(req.target, "/queues/q1");
}
