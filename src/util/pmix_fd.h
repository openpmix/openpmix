/*
 * Copyright (c) 2008-2014 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2009      Sandia National Laboratories. All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 *
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* @file */

#ifndef PMIX_UTIL_FD_H_
#define PMIX_UTIL_FD_H_

#include "src/include/pmix_config.h"
#include "pmix_common.h"
#include "src/class/pmix_object.h"

BEGIN_C_DECLS

#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#include <fcntl.h>
#include <stdio.h>
#include <sys/types.h>

/* Where the platform has it, a file is opened close-on-exec - pass this in
 * open()'s flags - so no fork and exec on another thread can come between
 * its open and a pmix_fd_set_cloexec(). Where it is 0, follow the open
 * with pmix_fd_set_cloexec() */
#ifdef O_CLOEXEC
#    define PMIX_O_CLOEXEC O_CLOEXEC
#else
#    define PMIX_O_CLOEXEC 0
#endif

/* Where the platform has it, a socket is created close-on-exec - pass this
 * in socket()'s type - so no fork and exec on another thread can come
 * between its creation and a pmix_fd_set_cloexec() */
#ifdef SOCK_CLOEXEC
#    define PMIX_SOCK_CLOEXEC SOCK_CLOEXEC
#else
#    define PMIX_SOCK_CLOEXEC 0
#endif

/**
 * Read a complete buffer from a file descriptor.
 *
 * @param fd File descriptor
 * @param len Number of bytes to read
 * @param buffer Pre-allocated buffer (large enough to hold len bytes)
 *
 * @returns PMIX_SUCCESS upon success.
 * @returns PMIX_ERR_BAD_PARAM if len is negative.
 * @returns PMIX_ERR_TIMEOUT if the fd closes before reading the full amount.
 * @returns PMIX_ERR_IN_ERRNO otherwise.
 *
 * Loop over reading from the fd until len bytes are read or an error
 * occurs.  EAGAIN and EINTR are transparently handled.
 *
 * EAGAIN is handled by retrying immediately, so this must only be
 * given a *blocking* fd: on a non-blocking one it becomes a spin loop
 * that burns a core until the peer supplies the data.
 */
PMIX_EXPORT pmix_status_t pmix_fd_read(int fd, int len, void *buffer);

/**
 * Write a complete buffer to a file descriptor.
 *
 * @param fd File descriptor
 * @param len Number of bytes to write
 * @param buffer Buffer to write from
 *
 * @returns PMIX_SUCCESS upon success.
 * @returns PMIX_ERR_BAD_PARAM if len is negative.
 * @returns PMIX_ERR_IN_ERRNO otherwise.
 *
 * Loop over writing to the fd until len bytes are written or an error
 * occurs.  EAGAIN and EINTR are transparently handled - so, as with
 * pmix_fd_read(), the fd must be a blocking one.
 */
PMIX_EXPORT pmix_status_t pmix_fd_write(int fd, int len, const void *buffer);

/**
 * pmix_fd_write() for a descriptor whose reader may have gone - a pipe the
 * host handed us, say. A write that would raise SIGPIPE fails with
 * PMIX_ERR_IN_ERRNO and errno EPIPE instead. Where the platform can turn
 * SIGPIPE off for one descriptor (F_SETNOSIGPIPE) that is done; otherwise
 * SIGPIPE is blocked on this thread around the write - which is enough
 * where, as on Linux, the signal goes to the thread that wrote - and one
 * raised meanwhile is taken before the thread's mask is restored. Not for
 * use between fork and exec.
 */
PMIX_EXPORT pmix_status_t pmix_fd_write_nosigpipe(int fd, int len, const void *buffer);

/**
 * One write(), as pmix_fd_write_nosigpipe() makes it: what write()
 * returns, with -1 and errno EPIPE where it would have raised SIGPIPE.
 * For a non-blocking descriptor whose caller handles a partial write.
 */
PMIX_EXPORT ssize_t pmix_fd_write_once_nosigpipe(int fd, const void *buffer, size_t len);

/**
 * Convenience function to set a file descriptor to be close-on-exec.
 *
 * @param fd File descriptor
 *
 * @returns PMIX_SUCCESS upon success (or if the system does not
 * support close-on-exec behavior).
 * @returns PMIX_ERR_IN_ERRNO otherwise.
 *
 * This is simply a convenience function because there's a few steps
 * to setting a file descriptor to be close-on-exec.
 */
PMIX_EXPORT pmix_status_t pmix_fd_set_cloexec(int fd);

/**
 * Convenience function to check if fd point to an accessible regular file.
 *
 * @param fd File descriptor
 *
 * @returns true if "fd" points to a regular file.
 * @returns false otherwise (including when "fd" cannot be fstat'd).
 */
PMIX_EXPORT bool pmix_fd_is_regular(int fd);

/**
 * Convenience function to check if fd point to an accessible character device.
 *
 * @param fd File descriptor
 *
 * @returns true if "fd" points to a character device.
 * @returns false otherwise (including when "fd" cannot be fstat'd).
 */
PMIX_EXPORT bool pmix_fd_is_chardev(int fd);

/**
 * Convenience function to check if fd point to an accessible block device.
 *
 * @param fd File descriptor
 *
 * @returns true if "fd" points to a block device.
 * @returns false otherwise (including when "fd" cannot be fstat'd).
 */
PMIX_EXPORT bool pmix_fd_is_blkdev(int fd);

/**
 * Close all open file descriptors other than stdin/out/err prior to
 * exec'ing a new binary.
 *
 * @param protected_fd An additional fd to leave open, or -1 for none.
 *
 * Where the OS lists the process's open descriptors (/dev/fd,
 * /proc/self/fd) only those are closed.  Everywhere else this falls
 * back to closing every fd below a bound, which is the smaller of
 * sysconf(_SC_OPEN_MAX) and the pmix_maxfd MCA parameter - see the
 * comment on that fallback for why the cap is needed.
 */
PMIX_EXPORT void pmix_close_open_file_descriptors(int protected_fd);

/**
 * Return a printable form of the address at the far end of a socket.
 *
 * @param fd A connected socket.
 *
 * @returns A NUL-terminated string, never NULL.  A peer that cannot be
 * named - getpeername failed, or the address family is not one this
 * renders - comes back as "Unknown" rather than as an error.
 *
 * The string lives in a single file-static buffer, so the result is
 * only valid until the next call and this is not safe to call from two
 * threads at once.  Copy it if you need to keep it.
 */
PMIX_EXPORT const char *pmix_fd_get_peer_name(int fd);

/**
 * fopen(3) with the descriptor close-on-exec.
 *
 * @param path The file to open.
 * @param mode "r", "w" or "a", optionally followed by "+": the modes
 * fopen() takes, with the file created as fopen() creates it (0666, less
 * the umask) for "w" and "a".
 *
 * @returns the stream, or NULL with errno set - EINVAL for a mode not
 * listed. The descriptor is close-on-exec from the open where the platform
 * has O_CLOEXEC (fopen's "e" is not portable), and from just after it
 * elsewhere.
 */
PMIX_EXPORT FILE *pmix_fd_fopen_cloexec(const char *path, const char *mode);

/**
 * dup2(2) with the standard streams named by number.
 *
 * @param src The fd to duplicate.
 * @param target 0, 1 or 2 to mean stdin/stdout/stderr as this process's
 * stdio actually has them, or any other fd number to pass straight to
 * dup2().
 *
 * @returns whatever dup2() returned: the new descriptor, or -1 with
 * errno set.  Note this is NOT a pmix_status_t.
 */
PMIX_EXPORT int pmix_fd_dup2(int src, int target);

/**
 * One open descriptor, shared by reference.
 *
 * Whoever makes it puts a descriptor it owns in fd; from then on the
 * holder owns it, and closes it when the last reference is released. A
 * descriptor that many messages carry - the same segment, handed to every
 * client - is held once this way, and each message takes a reference
 * instead of a duplicate: a reply queued to a peer that is not reading
 * costs this process no descriptor of its own. (Once a message is sent,
 * the kernel still counts each descriptor it carries against the
 * sender until the receiver reads it.)
 */
typedef struct pmix_fd_holder_t {
    pmix_object_t super;
    /** the descriptor, or -1 */
    int fd;
} pmix_fd_holder_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_fd_holder_t);

END_C_DECLS

#endif
