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

#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#ifndef FUSE_USE_VERSION
#define FUSE_USE_VERSION 317
#endif

// macFUSE defaults to Darwin-flavoured signatures for several fuse_operations;
// the adaptor implements the vanilla POSIX ones, as on Linux.
#if defined(__APPLE__) && !defined(FUSE_DARWIN_ENABLE_EXTENSIONS)
#define FUSE_DARWIN_ENABLE_EXTENSIONS 0
#endif

#if FUSE_USE_VERSION >= 30
#include <fuse3/fuse.h>
#include <fuse3/fuse_lowlevel.h>
#else
#include <fuse/fuse.h>
#include <fuse/fuse_lowlevel.h>
#endif

namespace photon {
namespace fs {

class IFileSystem;

int fuser_go(IFileSystem* fs, int argc, char* argv[]);

int fuser_go_exportfs(IFileSystem* fs, int argc, char* argv[]);

void set_fuse_fs(IFileSystem* fs);

fuse_operations* get_fuse_xmp_oper();

int run_fuse(int argc, char *argv[],
    const struct fuse_operations *op,
    void *user_data);

int run_fuse_ll(int argc, char *argv[],
    const struct fuse_lowlevel_ops *llops,
    void *user_data);

}
}
