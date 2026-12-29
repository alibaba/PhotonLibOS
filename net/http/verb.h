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

#pragma once
#include <photon/common/string_view.h>
#include <photon/common/conststr.h>
#ifdef DELETE
#undef DELETE
#endif
namespace photon {
namespace net {
namespace http {
DEFINE_ENUM_STR(Verb, verbstr, GET, POST, HEAD, PUT, PATCH, DELETE, OPTIONS,
                CONNECT, TRACE, PROPFIND, PROPPATCH, MKCOL, COPY, MOV, LOCK,
                UNLOCK, SEARCH, MSEARCH, BIND, REBIND, UNBIND, ACL, REPORT,
                MKACTIVITY, CHECKOUT, MERGE, NOTIFY, SUBSCRIBE, UNSUBSCRIBE,
                PURGE, MKCALENDAR, LINK, UNLINK, UNKNOWN);
static_assert((int)Verb::UNKNOWN == (int)decltype(verbstr)::size() - 1,
              "UNKNOWN must be the last Verb");
Verb string_to_verb(std::string_view v);
} // namespace http
} // namespace net
} // namespace photon
