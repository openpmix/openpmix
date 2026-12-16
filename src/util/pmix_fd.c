/*
 * Copyright (c) 2008-2022 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2009      Sandia National Laboratories. All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022      The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "pmix_common.h"

#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_ARPA_INET_H
#    include <arpa/inet.h>
#endif
#ifdef HAVE_NETINET_IN_H
#    include <netinet/in.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_PWD_H
#    include <pwd.h>
#endif
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif
#ifdef HAVE_STRINGS_H
#    include <strings.h>
#endif
#include <ctype.h>

#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_string_copy.h"
#include "src/runtime/pmix_rte.h"

/*
 * Simple loop over reading from a fd
 */
pmix_status_t pmix_fd_read(int fd, int len, void *buffer)
{
    size_t l2;
    ssize_t rc;
    char *b = buffer;

    if (0 > len) {
        return PMIX_ERR_BAD_PARAM;
    } else if (0 == len) {
        return PMIX_SUCCESS;
    }

    l2 = len;
    while (0 < l2) {
        rc = read(fd, b, l2);
        if (0 > rc && (EAGAIN == errno || EINTR == errno)) {
            continue;
        } else if (0 < rc) {
            l2 -= rc;
            b += rc;
        } else if (0 == rc) {
            return PMIX_ERR_TIMEOUT;
        } else {
            return PMIX_ERR_IN_ERRNO;
        }
    }
    return PMIX_SUCCESS;
}

/*
 * Simple loop over writing to an fd
 */
pmix_status_t pmix_fd_write(int fd, int len, const void *buffer)
{
    size_t l2;
    ssize_t rc;
    const char *b = buffer;

    if (0 > len) {
        return PMIX_ERR_BAD_PARAM;
    } else if (0 == len) {
        return PMIX_SUCCESS;
    }

    l2 = len;
    while (0 < l2) {
        rc = write(fd, b, l2);
        if (0 > rc && (EAGAIN == errno || EINTR == errno)) {
            continue;
        } else if (0 < rc) {
            l2 -= rc;
            b += rc;
        } else {
            return PMIX_ERR_IN_ERRNO;
        }
    }

    return PMIX_SUCCESS;
}

#ifndef F_SETNOSIGPIPE
/* SIGPIPE blocked on this thread, around one write - see pmix_fd.h */
static bool pipe_block(sigset_t *saved)
{
    sigset_t pipeset;

    sigemptyset(&pipeset);
    sigaddset(&pipeset, SIGPIPE);
    return 0 == pthread_sigmask(SIG_BLOCK, &pipeset, saved);
}

/* and back as it was. On a thread that had it unblocked, only one we
 * raised can be pending - take it, or it is delivered when the mask is
 * restored. sigwait() returns at once for a signal already pending */
static void pipe_unblock(const sigset_t *saved)
{
    sigset_t pipeset, pending;
    int sig, err = errno;

    sigemptyset(&pipeset);
    sigaddset(&pipeset, SIGPIPE);
    if (!sigismember(saved, SIGPIPE) && 0 == sigpending(&pending) &&
        sigismember(&pending, SIGPIPE)) {
        (void) sigwait(&pipeset, &sig);
    }
    (void) pthread_sigmask(SIG_SETMASK, saved, NULL);
    errno = err;
}
#endif

pmix_status_t pmix_fd_write_nosigpipe(int fd, int len, const void *buffer)
{
#ifdef F_SETNOSIGPIPE
    (void) fcntl(fd, F_SETNOSIGPIPE, 1);
    return pmix_fd_write(fd, len, buffer);
#else
    sigset_t saved;
    pmix_status_t rc;

    if (!pipe_block(&saved)) {
        return pmix_fd_write(fd, len, buffer);
    }
    rc = pmix_fd_write(fd, len, buffer);
    pipe_unblock(&saved);
    return rc;
#endif
}

ssize_t pmix_fd_write_once_nosigpipe(int fd, const void *buffer, size_t len)
{
#ifdef F_SETNOSIGPIPE
    (void) fcntl(fd, F_SETNOSIGPIPE, 1);
    return write(fd, buffer, len);
#else
    sigset_t saved;
    ssize_t n;

    if (!pipe_block(&saved)) {
        return write(fd, buffer, len);
    }
    n = write(fd, buffer, len);
    pipe_unblock(&saved);
    return n;
#endif
}

pmix_status_t pmix_fd_set_cloexec(int fd)
{
#ifdef FD_CLOEXEC
    int flags;

    /* Stevens says that we should get the fd's flags before we set
       them.  So say we all. */
    flags = fcntl(fd, F_GETFD, 0);
    if (-1 == flags) {
        return PMIX_ERR_IN_ERRNO;
    }

    if (-1 == fcntl(fd, F_SETFD, FD_CLOEXEC | flags)) {
        return PMIX_ERR_IN_ERRNO;
    }
#endif

    return PMIX_SUCCESS;
}

FILE *pmix_fd_fopen_cloexec(const char *path, const char *mode)
{
    int flags, fd, save;
    FILE *fp;

    if (NULL == path || NULL == mode) {
        errno = EINVAL;
        return NULL;
    }
    switch (mode[0]) {
    case 'r':
        flags = O_RDONLY;
        break;
    case 'w':
        flags = O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case 'a':
        flags = O_WRONLY | O_CREAT | O_APPEND;
        break;
    default:
        errno = EINVAL;
        return NULL;
    }
    if ('+' == mode[1]) {
        flags = (flags & ~(O_RDONLY | O_WRONLY)) | O_RDWR;
    } else if ('\0' != mode[1]) {
        errno = EINVAL;
        return NULL;
    }
    fd = open(path, flags | PMIX_O_CLOEXEC, 0666);
    if (0 > fd) {
        return NULL;
    }
    if (0 == PMIX_O_CLOEXEC) {
        (void) pmix_fd_set_cloexec(fd);
    }
    fp = fdopen(fd, mode);
    if (NULL == fp) {
        save = errno;
        close(fd);
        errno = save;
    }
    return fp;
}

bool pmix_fd_is_regular(int fd)
{
    struct stat buf;
    /* coverity[TOCTOU] */
    if (fstat(fd, &buf)) {
        return false;
    }
    return S_ISREG(buf.st_mode);
}

bool pmix_fd_is_chardev(int fd)
{
    struct stat buf;
    /* coverity[TOCTOU] */
    if (fstat(fd, &buf)) {
        return false;
    }
    return S_ISCHR(buf.st_mode);
}

bool pmix_fd_is_blkdev(int fd)
{
    struct stat buf;
    /* coverity[TOCTOU] */
    if (fstat(fd, &buf)) {
        return false;
    }
    return S_ISBLK(buf.st_mode);
}

#if PMIX_ENABLE_IPV6
static char str[INET6_ADDRSTRLEN];
#else
static char str[INET_ADDRSTRLEN];
#endif

const char *pmix_fd_get_peer_name(int fd)
{
    const char *ret = NULL;
    /* use sockaddr_storage, not sockaddr: a bare struct sockaddr is only
     * 16 bytes and cannot hold an IPv6 (sockaddr_in6, 28 bytes) address,
     * so getpeername() of an IPv6 peer would truncate the address and the
     * subsequent inet_ntop() would read past the end of the struct */
    struct sockaddr_storage sa;
    socklen_t slt = (socklen_t) sizeof(sa);
    int rc;

    memset(str, 0, sizeof(str));

    rc = getpeername(fd, (struct sockaddr *) &sa, &slt);
    if (0 != rc) {
        pmix_string_copy(str, "Unknown", sizeof(str));
        ret = str;
        return ret;
    }

    if (AF_INET == sa.ss_family) {
        struct sockaddr_in *si;
        si = (struct sockaddr_in *) &sa;
        ret = inet_ntop(AF_INET, &(si->sin_addr), str, INET_ADDRSTRLEN);
    }
#if PMIX_ENABLE_IPV6
    else if (AF_INET6 == sa.ss_family) {
        struct sockaddr_in6 *si6;
        si6 = (struct sockaddr_in6 *) &sa;
        ret = inet_ntop(AF_INET6, &(si6->sin6_addr), str, INET6_ADDRSTRLEN);
    }
#endif

    if (NULL == ret) {
        /* either the family was one we do not render, or inet_ntop
         * itself failed - and the caller is promised a printable name,
         * not a pointer it has to check.  This string is guaranteed to
         * be <= INET_ADDRSTRLEN */
        memset(str, 0, sizeof(str));
        pmix_string_copy(str, "Unknown", sizeof(str));
        ret = str;
    }

    return ret;
}

static int fdmax = -1;

/* close all open file descriptors w/ exception of stdin/stdout/stderr
 and the pipe up to the parent. */
void pmix_close_open_file_descriptors(int protected_fd)
{
#if defined(__APPLE__)
    DIR *dir = opendir("/dev/fd");
#else  /* Linux */
    DIR *dir = opendir("/proc/self/fd");
#endif  /* defined(__APPLE__) */
    struct dirent *files;
    int dir_scan_fd = -1;

    if (NULL == dir) {
        goto slow;
    }

    /* grab the fd of the opendir above so we don't close in the
     * middle of the scan. */
    dir_scan_fd = dirfd(dir);
    if (0 > dir_scan_fd) {
        closedir(dir);
        goto slow;
    }

    while (NULL != (files = readdir(dir))) {
        if (!isdigit((unsigned char) files->d_name[0])) {
            continue;
        }
        /* strtol reports failure by setting errno and leaves it alone
         * otherwise, so it has to start from a known value - reading a
         * stale EINVAL/ERANGE left by some earlier call would abandon a
         * perfectly good scan for the slow path */
        errno = 0;
        int fd = strtol(files->d_name, NULL, 10);
        if (EINVAL == errno || ERANGE == errno) {
            closedir(dir);
            goto slow;
        }
        if (3 <= fd && fd != protected_fd && fd != dir_scan_fd) {
            close(fd);
        }
    }
    closedir(dir);
    return;

slow:
    // close *all* file descriptors -- slow
    if (0 > fdmax) {
        long sysmax = sysconf(_SC_OPEN_MAX);
        /* sysconf answers -1 when the limit is indeterminate, and the
         * note below records that it can also answer a number no int
         * can hold.  Clamp while the value is still a long: truncating
         * such a number into an int can land on a negative, and then
         * the loop at the bottom closes nothing at all - silently
         * handing every open descriptor to the exec'd image, which is
         * the one thing this function exists to prevent */
        if (0 > sysmax || (long) INT_MAX < sysmax) {
            sysmax = INT_MAX;
        }
        fdmax = (int) sysmax;
    }
    // On some OS's (e.g., macOS), the value returned by
    // sysconf(_SC_OPEN_MAX) can be set by the user via "ulimit -n X",
    // where X can be -1 (unlimited) or a positive integer. On macOS
    // in particular, if the user does not set this value, it's
    // unclear how the default value is chosen.  Some users have
    // reported seeing arbitrarily large default values (in the
    // billions), resulting in a very large loop over close() that can
    // take minutes/hours to complete, leading the user to think that
    // the app has hung.  To avoid this, ensure that we cap the max FD
    // that we'll try to close.  This is not a perfect scheme, and
    // there's uncertainty on how the macOS default value works, so we
    // provide the pmix_maxfd MCA var to allow the user to set the max
    // FD value if needed.
    if (pmix_maxfd < fdmax) {
        fdmax = pmix_maxfd;
    }
    for (int fd = 3; fd < fdmax; fd++) {
        if (fd != protected_fd) {
            close(fd);
        }
    }
}

int pmix_fd_dup2(int src, int target)
{
    int ret;

#ifdef HAVE_FILENO_UNLOCKED
    if (0 == target) {
        ret = dup2(src, fileno_unlocked(stdin));
    } else if (1 == target) {
        ret = dup2(src, fileno_unlocked(stdout));
    } else if (2 == target) {
        ret = dup2(src, fileno_unlocked(stderr));
    } else {
        ret = dup2(src, target);
    }
#else
    if (0 == target) {
        ret = dup2(src, fileno(stdin));
    } else if (1 == target) {
        ret = dup2(src, fileno(stdout));
    } else if (2 == target) {
        ret = dup2(src, fileno(stderr));
    } else {
        ret = dup2(src, target);
    }
#endif
    return ret;
}

static void fd_holder_construct(pmix_fd_holder_t *h)
{
    h->fd = -1;
}

static void fd_holder_destruct(pmix_fd_holder_t *h)
{
    if (0 <= h->fd) {
        (void) close(h->fd);
        h->fd = -1;
    }
}

PMIX_CLASS_INSTANCE(pmix_fd_holder_t, pmix_object_t, fd_holder_construct, fd_holder_destruct);
