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

// Internal ASan helpers shared by thread.cpp and the stack allocators.
// NOT part of the public thread API (no include/photon symlink).

#include <stddef.h>

#if defined(__has_feature)
#   if __has_feature(address_sanitizer) // for clang
#       ifndef __SANITIZE_ADDRESS__
#           define __SANITIZE_ADDRESS__ // GCC already sets this
#       endif
#   endif
#endif

#ifdef __SANITIZE_ADDRESS__
extern "C" {
// Check out sanitizer/asan_interface.h and sanitizer/common_interface_defs.h
// in compiler-rt for documentation.
void __sanitizer_start_switch_fiber(void** fake_stack_save, const void* bottom,
                                    size_t size);
void __sanitizer_finish_switch_fiber(void* fake_stack_save,
                                     const void** bottom_old, size_t* size_old);
void __asan_poison_memory_region(const volatile void* addr, size_t size);
void __asan_unpoison_memory_region(const volatile void* addr, size_t size);
int __asan_address_is_poisoned(const volatile void* addr);
void* __asan_region_is_poisoned(void* beg, size_t size);
}

#define ASAN_POISON_STACK(addr, size) \
    __asan_poison_memory_region((addr), (size))
#define ASAN_UNPOISON_STACK(addr, size) \
    __asan_unpoison_memory_region((addr), (size))

#else
#define ASAN_POISON_STACK(addr, size) ((void)(addr), (void)(size))
#define ASAN_UNPOISON_STACK(addr, size) ((void)(addr), (void)(size))
#endif
