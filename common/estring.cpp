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

#include "estring.h"
#include <algorithm>

size_t estring_view::find_first_of(const charset& set) const
{
    auto it = begin();
    for (;it != end(); ++it)
        if (set.test(*it))
            return it - begin();
    return npos;
}

size_t estring_view::find_first_not_of(const charset& set) const
{
    auto it = begin();
    for (;it != end(); ++it)
        if (!set.test(*it))
            return it - begin();
    return npos;
}

size_t estring_view::find_last_of(const charset& set) const
{
    auto it = rbegin();
    for (;it != rend(); ++it)
        if (set.test(*it))
            return &*it - &*begin();
    return npos;
}

size_t estring_view::find_last_not_of(const charset& set) const
{
    auto it = rbegin();
    for (;it != rend(); ++it)
        if (!set.test(*it))
            return &*it - &*begin();
    return npos;
}

template<size_t N, typename P> inline
size_t _to_uint64_check(estring_view s, uint64_t* v, P parse_digit) {
    size_t i = 0, val = 0;
    for (; i < s.size(); i++) {
        unsigned char c = parse_digit(s[i]);
        if (c >= N) break;
        val = val * N + c;
    }
    if (likely(v)) *v = val;
    return i;
}

size_t estring_view::to_uint64_check(uint64_t* v) const {
    return _to_uint64_check<10>(*this, v, [](char c) { return c - '0'; });
}

inline char hex_char_to_digit(char c) {
    unsigned char cc = c - '0';
    if (cc < 10) return cc;
    const unsigned char mask = 'a' - 'A';
    static_assert(mask == 32, "..."); // single digit
    c |= mask; // unified to 'a'..'f'
    cc = c - 'a';
    return (cc < 6) ? (cc + 10) : -1;
}

size_t estring_view::hex_to_uint64_check(uint64_t* v) const {
    return _to_uint64_check<16>(*this, v, hex_char_to_digit);
}

size_t estring_view::to_double_check(double* v) {
    const int MAX = 32;
    char buf[MAX + 1], n;
    if (size() >= MAX) {
        memcpy(buf, data(), n = MAX);
    } else {
        memcpy(buf, data(), n = size());
    }
    buf[(int)n] = '\0';
    char* endptr = nullptr;
    double val = strtod(buf, &endptr);
    assert(buf <= endptr && endptr <= buf + n);
    if (likely(v)) *v = val;
    return endptr - buf;
}

estring& estring::append(uint64_t x)
{
    auto begin = size();
    do
    {
        *this += '0' + x % 10;
        x /= 10;
    } while(x);
    auto end = size();
    auto ptr = &(*this)[0];
    std::reverse(ptr + begin, ptr + end);
    return *this;
}

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>().append(0ULL))>::value,
    "estring append uint64 should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>().append('0'))>::value,
    "estring append char should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>().append("Hello"))>::value,
    "estring append char* should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>().append(std::declval<char*>(), 5))>::value,
    "estring append char* and size should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>().append(std::declval<std::string>()))>::value,
    "estring append std::string should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>().append(std::declval<std::string_view>()))>::value,
    "estring append std::string_view should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>() += 0ULL)>::value,
    "estring += uint64 should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>() += '0')>::value,
    "estring += char should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>() += "Hello")>::value,
    "estring += char* should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>() += std::declval<std::string>())>::value,
    "estring += std::string should return estring"
);

static_assert(
    std::is_same<estring&, decltype(std::declval<estring>() += std::declval<std::string_view>())>::value,
    "estring += std::string_view should return estring"
);

namespace photon {

inline uint64_t toupper_fast8(uint64_t x) {
    uint64_t is_lower = check_cases(x, 'a', 'z');
    return x ^ (is_lower >> 2);
}

template<typename F1, typename F8> inline
void convert_case(char* out, const char* in, size_t len, F1 f1, F8 f8) {
    if (unlikely(len == 0))
        len = strlen(in);
    if (unlikely(len < 8)) {
        for (size_t i = 0; i < len; i++)
            out[i] = f1(in[i]);
    } else {
        for (size_t i = 0; i < len/8*8; i+=8)
            *(uint64_t*)&out[i] = f8(*(uint64_t*)&in[i]);
        *(uint64_t*)&out[len-8] = f8(*(uint64_t*)&in[len-8]);
    }
    out[len] = '\0';
}

void tolower_fast(char* out, const char* in, size_t len) {
    convert_case(out, in, len,
        [](char x)     { return tolower_fast(x); },
        [](uint64_t x) { return tolower_fast8(x); });
}

void toupper_fast(char* out, const char* in, size_t len) {
    convert_case(out, in, len,
        [](char x)     { return toupper_fast(x); },
        [](uint64_t x) { return toupper_fast8(x); });
}

inline uint64_t icmp8(const char* a, const char* b) {
    auto ca = tolower_fast8(*(uint64_t*)a);
    auto cb = tolower_fast8(*(uint64_t*)b);
    return __builtin_bswap64(ca) - __builtin_bswap64(cb);
}
inline int spaceship(uint64_t x) {
    uint32_t high = x >> 32, low = x & 0xffffffff;
    return int(high | (low >> 1) | (low & 1));
}
int stricmp_fast(std::string_view a, std::string_view b) {
    size_t i = 0, len = std::min(a.size(), b.size());
    if (unlikely(len < 8)) {
        for (; i < len; i++) {
            auto ca = tolower_fast(a[i]);
            auto cb = tolower_fast(b[i]);
            if (auto x = ca - cb)
                return x;
        }
        return spaceship(a.size() - b.size());
    }
    for (; i < len/8*8; i+=8)
        if (auto x = icmp8(&a[i], &b[i]))
            return spaceship(x);
    if (likely(i < len)) // len >= 8
        if (auto x = icmp8(&a[len-8], &b[len-8]))
            return spaceship(x);
    return spaceship(a.size() - b.size());
}

static std::string_view entity(char c) {
    switch (c) {
        case '&':  return "&amp;";
        case '<':  return "&lt;";
        case '>':  return "&gt;";
        case '\'': return "&apos;";
        case '"':  return "&quot;";
        case '\t': return "&#x9;";
        case '\n': return "&#xA;";
        case '\r': return "&#xD;";
        default:   return {};
    }
}

size_t xml_escaper::escaped_size(std::string_view text) {
    size_t size = text.size();
    for (char c : text) {
        auto e = entity(c);
        if (!e.empty()) size += e.size() - 1;
    }
    return size;
}

void xml_escaper::append(estring& out, std::string_view text) {
    size_t start = 0;
    for (size_t i = 0; i < text.size(); i++) {
        auto e = entity(text[i]);
        if (likely(e.empty())) continue;
        if (i > start) out.append(text.data() + start, i - start);
        out.append(e.data(), e.size());
        start = i + 1;
    }
    if (likely(start < text.size()))
        out.append(text.data() + start, text.size() - start);
}

}