/*
 * SPDX-License-Identifier: MIT
 *
 * Stand-in for libdrm's libsync.h on macOS (RADV, src/amd/common/darwin).
 * There are no Linux sync_file fds on macOS: everything reports -ENOSYS.
 * The Darwin sync provider never hands out a sync_file, so these are only
 * reached if RADV is asked to merge or wait on one.
 */
#ifndef DARWIN_LIBSYNC_H
#define DARWIN_LIBSYNC_H

#include <errno.h>

static inline int
sync_wait(int fd, int timeout)
{
   return -ENOSYS;
}

static inline int
sync_merge(const char *name, int fd1, int fd2)
{
   return -ENOSYS;
}

static inline int
sync_accumulate(const char *name, int *fd1, int fd2)
{
   return -ENOSYS;
}

#endif
