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
#include <photon/common/estring.h>
#include <photon/common/string_view.h>

namespace photon {

// XML escaping rules for estring::escape. Carriage returns and tabs stay as
// character references, since XML parsers would otherwise normalize them away.
struct xml_escaper {
    static std::string_view entity(char c) {
        switch (c) {
            case '&': return {"&amp;", 5};
            case '<': return {"&lt;", 4};
            case '>': return {"&gt;", 4};
            case '\'': return {"&apos;", 6};
            case '"': return {"&quot;", 6};
            case '\t': return {"&#x9;", 5};
            case '\n': return {"&#xA;", 5};
            case '\r': return {"&#xD;", 5};
            default: return {};
        }
    }

    static size_t escaped_size(std::string_view text) {
        size_t size = text.size();
        for (char c : text) {
            auto e = entity(c);
            if (!e.empty()) size += e.size() - 1;
        }
        return size;
    }

    static void append(estring& out, std::string_view text) {
        size_t start = 0;
        for (size_t i = 0; i < text.size(); i++) {
            auto e = entity(text[i]);
            if (e.empty()) continue;
            if (i > start) out.append(text.data() + start, i - start);
            out.append(e.data(), e.size());
            start = i + 1;
        }
        if (start < text.size())
            out.append(text.data() + start, text.size() - start);
    }
};

using xml_escaped = estring::escape<xml_escaper>;

}  // namespace photon
