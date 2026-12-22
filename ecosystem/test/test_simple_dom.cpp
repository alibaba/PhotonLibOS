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

#include "../simple_dom.h"
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <vector>
#include <memory>
#include <string>
#include <algorithm>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include "../../test/gtest.h"

using namespace std;
using namespace photon::SimpleDOM;

// OSS list response
static char xml[] = R"(
<?xml version="1.0" encoding="UTF-8"?>
<ListBucketResult category = "flowers">
  <Name>examplebucket</Name>
  <Prefix></Prefix>
  <Marker>test1.txt</Marker>
  <MaxKeys>2</MaxKeys>
  <Delimiter></Delimiter>
  <EncodingType>url</EncodingType>
  <IsTruncated>true</IsTruncated>
  <NextMarker>test100.txt</NextMarker>
  <Contents>
    <Key>test10.txt</Key>
    <LastModified>2020-05-26T07:50:18.000Z</LastModified>
    <ETag>"C4CA4238A0B923820DCC509A6F75****"</ETag>
    <Type>Normal</Type>
    <Size>1</Size>
    <StorageClass>Standard</StorageClass>
    <Owner>
      <ID>1305433xxx</ID>
      <DisplayName>1305433xxx</DisplayName>
    </Owner>
  </Contents>
  <asdf>asdf</asdf>
  <Contents>
    <Key>test100.txt</Key>
    <LastModified>2020-05-26T07:50:20.000Z</LastModified>
    <ETag>"C4CA4238A0B923820DCC509A6F75****"</ETag>
    <Type>Normal</Type>
    <Size>1</Size>
    <StorageClass>Standard</StorageClass>
    <Owner>
      <ID>1305433xxx</ID>
      <DisplayName>1305433xxx</DisplayName>
    </Owner>
  </Contents>
</ListBucketResult>
)";

using ObjectList = vector<tuple<int64_t, unsigned char, string_view, int64_t, bool>>;

const int64_t DT_DIR = 10;
const int64_t DT_REG = 20;

void print_all1(Node node) {
    for (size_t i = 0; i < node.num_children(); ++i) {
        auto x = node.get(i);
        LOG_DEBUG(x.key(), '=', x.value());
    }
}

void print_all2(Node node) {
    for (auto x = node.get(0); x; x = x.next()) {
        LOG_DEBUG(x.key(), '=', x.value());
    }
}

static __attribute__((noinline))
int do_list_object(string_view prefix, ObjectList& result, string* marker) {
    auto doc = parse(xml, sizeof(xml)-1, DOC_XML);
    EXPECT_TRUE(doc);
    auto list_bucket_result = doc["ListBucketResult"];
    auto attr = list_bucket_result.get_attributes();
    EXPECT_EQ(attr.num_children(), 1);
    EXPECT_EQ(attr["category"], "flowers");
/*
    print_all1(list_bucket_result);
    auto c = list_bucket_result.get("Contents");
    LOG_DEBUG(VALUE(c.key()));
    print_all1(c);
    c = c.next();
    LOG_DEBUG(VALUE(c.key()));
    print_all2(c);
*/
    for (auto child: list_bucket_result.enumerable_children("Contents")) {
        auto key = child["Key"];
        EXPECT_TRUE(key);
        auto size = child["Size"];
        EXPECT_TRUE(size);
        auto text = key.to_string_view();
        auto dsize = size.to_int64_t();
        LOG_DEBUG(VALUE(text), VALUE(dsize));
        result.emplace_back(0, DT_REG, text.substr(prefix.size()),
                                dsize, text.size() == prefix.size());
/*      if (m_stat_pool) {
            string_view fname(text);
            fname.back() == '/' ? update_stat_cache(fname, 0, OSS_DIR_MODE)
                                : update_stat_cache(fname, dsize, OSS_FILE_MODE);
        }
*/  }
    for (auto child: list_bucket_result.enumerable_children("CommonPrefixes")) {
        auto key = child["Prefix"];
        EXPECT_TRUE(key);
        auto dirname = key.to_string_view();
        if (dirname.back() == '/') dirname.remove_suffix(1);
        // update_stat_cache(dirname, 0, OSS_DIR_MODE);
        dirname.remove_prefix(prefix.size());
        result.emplace_back(0, DT_DIR, dirname, 0, false);
    }
    if (marker) {
        auto next_marker = list_bucket_result["NextMarker"];
        if  (next_marker) *marker = next_marker.to_string_view();
        else marker->clear();
    }
    return 0;
}

TEST(simple_dom, oss_list) {
    ObjectList list;
    string marker;
    do_list_object("", list, &marker);
    static ObjectList truth = {
        {0, DT_REG, "test10.txt",  1, false},
        {0, DT_REG, "test100.txt", 1, false},
    };
    EXPECT_EQ(list, truth);
    EXPECT_EQ(marker, "test100.txt");
}

void expect_eq_kvs(Node node, const char * const *  truth, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        auto x = truth + i * 2;
        auto q = node[x[0]];
        LOG_DEBUG("expect node['`'] => '`' (got `)", x[0], x[1], q.to_string_view());
        EXPECT_EQ(q, x[1]);
    }
}

template<size_t N> inline
void expect_eq_kvs(Node node, const char* const (&truth)[N][2]) {
     expect_eq_kvs(node, &truth[0][0], N);
}

void expect_eq_vals(Node node, const char * const *  truth, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        auto x = truth[i];
        auto q = node[i];
        LOG_DEBUG("expect node[`] => '`' (got '`')", i, x, q.to_string_view());
        EXPECT_EQ(q, x);
    }
}

template<size_t N> inline
void expect_eq_vals(Node node, const char * const (&truth)[N]) {
     expect_eq_vals(node, truth, N);
}

void expect_types(Node node, const std::pair<const char*, uint8_t>* truth, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        auto val = node[truth[i].first];
        EXPECT_EQ(val.type(), truth[i].second);
    }
}

template<size_t N> inline
void expect_types(Node node, const std::pair<const char*, uint8_t> (&truth)[N]) {
    return expect_types(node, truth, N);
}

TEST(simple_dom, json) {
    static char json0[] = R"({
        "hello": "world",
        "t": true ,
        "f": false,
        "n": null,
        "i": -123,
        "pi": 3.1416,
        "a": [1, 2, 3, 4],
    })";
    auto doc = parse(json0, sizeof(json0)-1, DOC_JSON);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc, {
        {"hello",   "world"},
        {"t",       "true"},
        {"f",       "false"},
        {"i",       "-123"},
        {"pi",      "3.1416"},
    });
    using TYPE = Node::TYPE;
    expect_types(doc, {{"hello", TYPE::STRING}, {"t", TYPE::BOOLEAN},
                       {"f", TYPE::BOOLEAN},    {"n", TYPE::null},
                       {"i", TYPE::NUMBER},     {"pi", TYPE::NUMBER},
                       {"a", TYPE::ARRAY}});
    EXPECT_EQ(doc["i"].to_int64_t(), -123);
    EXPECT_NEAR(doc["pi"].to_double(), 3.1416, 1e-5);
    expect_eq_vals(doc["a"], {"1", "2", "3", "4"});
}

TEST(simple_dom, json_string_braces) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {R"({"value":"{"})", "{"},
        {R"({"value":"}"})", "}"},
        {R"({"value":"}}{{"})", "}}{{"},
        {R"({"value":"{}"})", "{}"},
        {R"({"value":"\u007b\u007d"})", "{}"},
        {R"({"value":"\"\\{\u0000}"})", std::string("\"\\{\0}", 5)},
        {R"(/* { */ {"value":"}"} /* } */)", "}"},
    };
    for (const auto& x : cases) {
        SCOPED_TRACE(x.first);
        auto doc = parse_copy(x.first.data(), x.first.size(), DOC_JSON);
        ASSERT_TRUE(doc);
        EXPECT_EQ(doc["value"].to_string_view(), estring_view(x.second));
    }
    const std::string json = R"({"{":"}","}":"{"})";
    auto doc = parse_copy(json.data(), json.size(), DOC_JSON);
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc["{"], "}");
    EXPECT_EQ(doc["}"], "{");
}

TEST(simple_dom, xml_text_with_greater_than) {
    const std::vector<std::string> texts = {
        R"(<root>1 > 0</root>)",
        R"(<root value="1 > 0"></root>)",
        R"(<root><child>left > right</child></root>)",
        R"(<root><!-- left < right -->ok</root>)",
        R"(<root><![CDATA[left < right]]></root>)",
    };
    for (const auto& text : texts) {
        SCOPED_TRACE(text);
        auto doc = parse_copy(text.data(), text.size(), DOC_XML);
        ASSERT_TRUE(doc);
    }

    const auto text = std::string(R"(<root value="1 > 0">1 > 0</root>)");
    auto doc = parse_copy(text.data(), text.size(), DOC_XML);
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc["root"].value(), "1 > 0");
    EXPECT_EQ(doc["root"].get_attributes()["value"], "1 > 0");
}

TEST(simple_dom, xml_trailer) {
    static char x0[] = " \n<a><b>1</b></a> \t\r\n";
    // RapidXML stops at the first NUL, so this NUL check is needed to reject
    // a truncated document whose prefix happens to be complete XML.
    static char x1[] = "<a></a>\0</a>";
    static std::pair<estring_view, bool> cases[] = {
        {x0, true},
        {{x1, sizeof(x1) - 1}, false},
    };
    for (auto x : cases) {
        SCOPED_TRACE(std::string(x.first));
        auto doc = parse((char*)x.first.data(), x.first.size(), DOC_XML);
        EXPECT_EQ(!!doc, x.second);
    }
}

TEST(simple_dom, illegal_formats) {
    auto ck_parse_copy = [](const std::vector<string>& formats, int type) {
        for (const auto& s : formats) {
            auto doc = parse_copy((const char*)s.data(), s.size(), type);
            EXPECT_FALSE(doc);
        }
    };
    auto ck_parse = [](std::vector<string>& formats, int type) {
        for (auto& s : formats) {
            auto doc = parse((char*)s.data(), s.size(), type);
            EXPECT_FALSE(doc);
        }
    };

    std::vector<std::string> xmls = {"xml1", "<<xml2>>", "4<xml>"};
    ck_parse_copy(xmls, DOC_XML);
    ck_parse(xmls, DOC_XML);
    std::vector<std::string> jsons = {"json1", "33{{json22}}22", "{3{json}}"};
    ck_parse_copy(jsons, DOC_JSON);
    ck_parse(jsons, DOC_JSON);
    std::vector<std::string> yamls = {"[1,2,3,4,5", "{{a:1,b:}", "{yaml3}}"};
    ck_parse_copy(yamls, DOC_YAML);
    ck_parse(yamls, DOC_YAML);
    std::vector<std::string> inis = {"ini1:", ":ini2", "ini3"};
    ck_parse_copy(inis, DOC_INI);
    ck_parse(inis, DOC_INI);
}

TEST(simple_dom, fix_trail) {
    static char s0[] = R"({"a":"b"}})";
    static char s1[] = R"({"a":"b")";
    static char s2[] = R"({"a":"b"} 	  )";
    static char s3[] = "{\"a\":\0\"b\"}";
    static char s4[] = R"({"a":"b"}garbage)";
    static char s5[] = R"({"a":"b"}{"c":"d"})";
    static char s6[] = "{\"a\":\"b\"}\0garbage";
    static std::pair<estring_view, bool> json[] = {
        {s0, false}, {s1, false}, {s2, true},
        {{s3, sizeof(s3) - 1}, false}, {s4, false}, {s5, false},
        {{s6, sizeof(s6) - 1}, true},
    };
    for (auto x: json) {
        auto doc = parse((char*)x.first.data(), x.first.size(), DOC_JSON);
        EXPECT_EQ(!!doc, x.second);
    }
}

TEST(simple_dom, not_null_terminated) {
    // texts are bounded by size, while the following chars must not be touched
    char j0[] = R"({"t": true, "f" : false, "s": "x"}{"t":)";
    auto n = estring_view(j0).find('}') + 1;
    auto doc = parse(j0, n, DOC_JSON);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc, {{"t", "true"}, {"f", "false"}, {"s", "x"}});
    using TYPE = Node::TYPE;
    expect_types(doc, {{"t", TYPE::BOOLEAN}, {"f", TYPE::BOOLEAN}, {"s", TYPE::STRING}});
    EXPECT_TRUE(doc["t"].to_bool());
    EXPECT_FALSE(doc["f"].to_bool());
    EXPECT_EQ(estring_view(j0 + n), R"({"t":)");

    char j1[] = R"({"a":"}xxxxxxxx)";
    n = estring_view(j1).find('}') + 1;
    EXPECT_FALSE(parse(j1, n, DOC_JSON));
    EXPECT_EQ(estring_view(j1 + n), "xxxxxxxx");

    char j2[] = {'{', '"', 'a', '"', ':', '"', '}', '"', '}'};
    doc = parse(j2, sizeof(j2), DOC_JSON);
    ASSERT_TRUE(doc);
    EXPECT_EQ(doc["a"], "}");

    char x0[] = "<a><b k='v'>1</b><c>2</c></a><a>";
    n = estring_view(x0).find("</a>") + 4;
    doc = parse(x0, n, DOC_XML);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc["a"], {{"b", "1"}, {"c", "2"}});
    EXPECT_EQ(doc["a"]["b"].get_attributes()["k"], "v");
    EXPECT_EQ(estring_view(x0 + n), "<a>");

    char x1[] = "<a><b>1</b></a  >";
    doc = parse(x1, sizeof(x1) - 1, DOC_XML);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc["a"], {{"b", "1"}});

    std::vector<std::string> xmls = {"<a/>", "<a></>", "<a></a><!-- -->", "<a></a><b>"};
    for (auto& s : xmls)
        EXPECT_FALSE(parse((char*)s.data(), s.size(), DOC_XML));
}

// all keys and values must refer to the input text in-situ, without copying
static void expect_in_situ(Node node, const char* begin, const char* end) {
    for (auto x = node.get(0); x; x = x.next()) {
        for (auto s: {x.key(), x.value()}) {
            if (s.empty()) continue;
            EXPECT_GE(s.data(), begin);
            EXPECT_LE(s.data() + s.size(), end);
        }
        expect_in_situ(x, begin, end);
    }
}

TEST(simple_dom, in_situ) {
    char j0[] = R"({"t": true, "f": false, "n": null, "i": -12, "pi": 3.14,
        "e": "a\"b\\c", "a": [true, 1, "x", {"k": false}]})";
    auto doc = parse(j0, sizeof(j0) - 1, DOC_JSON);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc, {{"t", "true"}, {"f", "false"}, {"i", "-12"},
                        {"pi", "3.14"}, {"e", "a\"b\\c"}});
    expect_eq_vals(doc["a"], {"true", "1", "x", ""});
    EXPECT_EQ(doc["a"][3]["k"], "false");
    expect_in_situ(doc, j0, j0 + sizeof(j0) - 1);

    char x0[] = "<a k='v'><b>1</b><c d=\"e\">2</c></a>";
    doc = parse(x0, sizeof(x0) - 1, DOC_XML);
    EXPECT_TRUE(doc);
    expect_in_situ(doc, x0, x0 + sizeof(x0) - 1);
    expect_in_situ(doc["a"].get_attributes(), x0, x0 + sizeof(x0) - 1);
    expect_in_situ(doc["a"]["c"].get_attributes(), x0, x0 + sizeof(x0) - 1);
}

TEST(simple_dom, leaf_children) {
    // leaves and empty containers must have no children
    char j0[] = R"({"s": "x", "i": 1, "t": true, "n": null, "o": {}, "a": []})";
    auto doc = parse(j0, sizeof(j0) - 1, DOC_JSON);
    EXPECT_TRUE(doc);
    for (auto k: {"s", "i", "t", "n", "o", "a"}) {
        auto x = doc[k];
        EXPECT_TRUE(x);
        EXPECT_EQ(x.num_children(), 0);
        EXPECT_FALSE(x.get(0));
        EXPECT_FALSE(x["k"]);
    }

    char x0[] = "<a k='v'><b>1</b><c/></a>";
    doc = parse(x0, sizeof(x0) - 1, DOC_XML);
    EXPECT_TRUE(doc);
    for (auto x: {doc["a"]["b"], doc["a"]["c"], doc["a"].get_attributes()["k"]}) {
        EXPECT_TRUE(x);
        EXPECT_EQ(x.num_children(), 0);
        EXPECT_FALSE(x.get(0));
    }
}

TEST(simple_dom, yaml0) {
    static char yaml0[] = "{foo: 1, bar: [2, 3], john: doe}";
    auto doc = parse(yaml0, sizeof(yaml0)-1, DOC_YAML);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc, {{"foo", "1"}, {"john", "doe"}});
    expect_eq_vals(doc["bar"], {"2", "3"});
}

TEST(simple_dom, yaml1) {
    static char yaml1[] = R"(
foo: says who
bar:
- 20
- 30
- oh so nice
- oh so nice (serialized)
john: in_scope
float: 2.4
digits: 2.400000
newkeyval: shiny and new
newkeyval (serialized): shiny and new (serialized)
newseq: []
newseq (serialized): []
newmap: {}
newmap (serialized): {}
I am something: indeed
)";
    auto doc = parse(yaml1, sizeof(yaml1)-1, DOC_YAML);
    EXPECT_TRUE(doc);
    expect_eq_kvs(doc, {
        {"foo",         "says who"},
        {"john",        "in_scope"},
        {"float",       "2.4"},
        {"digits",      "2.400000"},
        {"newkeyval",   "shiny and new"},
        {"I am something", "indeed"},
    });
    expect_eq_vals(doc["bar"], {"20", "30",
        "oh so nice", "oh so nice (serialized)"});
}

static char example_ini[] = R"(
[protocol]               ; Protocol configuration
version=6                ; IPv6

[user]
name = Bob Smith         ; Spaces around '=' are stripped
email = bob@smith.com    ; And comments (like this) ignored
active = true            ; Test a boolean
pi = 3.14159             ; Test a floating point number
trillion = 1000000000000 ; Test 64-bit integers

[protocol]               ; Protocol configuration
  ver  =   4                ; IPv4

[section1]
single1 = abc
single2 = xyz
[section3]
single: ghi
multi: the quick
name = bob smith  ; comment line 1
                  ; comment line 2
foo = bar ;c1

[comment_test]
test1 = 1;2;3 ; only this will be a comment
test2 = 2;3;4;this won't be a comment, needs whitespace before ';'
test;3 = 345 ; key should be "test;3"
test4 = 4#5#6 ; '#' only starts a comment at start of line
#test5 = 567 ; entire line commented
 # test6 = 678 ; entire line commented, except in MULTILINE mode
test7 = ; blank value, except if inline comments disabled
test8 =; not a comment, needs whitespace before ';'

[colon_tests]
Content-Type: text/html
foo:bar
adams : 42
funny1 : with = equals
funny2 = with : colons
funny3 = two = equals
funny4 : two : colons


)";

TEST(simple_dom, ini) {
    auto doc = parse(example_ini, sizeof(example_ini)-1, DOC_INI);
    EXPECT_TRUE(doc);
    EXPECT_EQ(doc.num_children(), 6);
    expect_eq_kvs(doc["protocol"], {
        {"version",  "6"},
        {"ver",      "4"},
    });
    expect_eq_kvs(doc["user"], {
        {"name",     "Bob Smith"},
        {"email",    "bob@smith.com"},
        {"active",   "true"},
        {"pi",       "3.14159"},
        {"trillion", "1000000000000"},
    });
    expect_eq_kvs(doc["section1"], {
        {"single1",   "abc"},
        {"single2",   "xyz"},
    });
    expect_eq_kvs(doc["section3"], {
        {"single",    "ghi"},
        {"multi",     "the quick"},
        {"name",      "bob smith"},
        {"foo",       "bar"},
    });
    expect_eq_kvs(doc["comment_test"], {
        {"test1",  "1;2;3"},
        {"test2",  "2;3;4;this won't be a comment, needs whitespace before ';'"},
        {"test;3", "345"},
        {"test4",  "4#5#6"},
        {"test7",  ""},
        {"test8",  "; not a comment, needs whitespace before ';'"},
    });
    expect_eq_kvs(doc["colon_tests"], {
        {"Content-Type",  "text/html"},
        {"foo",     "bar"},
        {"adams",   "42"},
        {"funny1",  "with = equals"},
        {"funny2",  "with : colons"},
        {"funny3",  "two = equals"},
        {"funny4",  "two : colons"},
    });
}
