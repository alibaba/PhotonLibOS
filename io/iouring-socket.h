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

#include <cstdint>

namespace photon {

__attribute__((visibility("hidden")))
uint64_t iouring_file_generation(int fd);

__attribute__((visibility("hidden")))
bool iouring_can_recv_now(uint64_t file_generation);

__attribute__((visibility("hidden")))
bool thread_has_pending_work();

} // namespace photon
