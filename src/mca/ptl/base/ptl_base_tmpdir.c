/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Whether a server's tmpdirs are ones only it, root, or whoever the host
 * gave them to can change - see docs/how-things-work/ptl.rst, "The
 * tmpdirs".
 *
 * A server makes its local socket's directory, and its pmix-user
 * directory, in its tmpdirs, and clients reach the socket by its path. A
 * user who could rename entries in a tmpdir, or in a directory above it,
 * could move the server's directory aside and put another at the name -
 * and the server's clients would then fail to connect. So at init, before
 * anything is made in them, a server walks each tmpdir's path from "/",
 * as OpenSSH's StrictModes does:
 *
 *   - every directory above the tmpdir must be owned by root, the
 *     server's user, or an id from outside the server's user namespace,
 *     and not writable by group or others - unless it has the sticky bit,
 *     or its group's only member is its owner (a user private group);
 *   - the tmpdir itself may be owned by anyone - a root server is often
 *     given a directory it made for a job's user - provided nobody but
 *     its owner can write it, with the same group exception; or else it
 *     passes the rule for the directories above, as /tmp does.
 *
 * A path that cannot be resolved - a loop of symbolic links, a directory
 * the server may not search - or a directory on it that cannot be
 * examined, is not one the walk can judge, and is treated as failing it.
 *
 * Failing that, the server refuses to start - or only says so, with
 * ptl_base_tmpdir_check=warn, or does not look, with "silent": for a
 * container whose tmpdir is a world-writable volume no other user shares,
 * such as a Kubernetes emptyDir at /tmp.
 *
 * A server running as root opens its report file (ptl_base_report_uri,
 * PMIX_TCP_REPORT_URI) under a rule of the same kind, and the same
 * parameter. Every directory on the file's path, the one it is in
 * included, must pass the rule for the directories above a tmpdir. Links
 * are not resolved first: the path is opened a component at a time, each
 * directory judged by what was opened, and a symbolic link on it is
 * followed only if root owns it. The file is opened from the last of
 * them. A server of any other user opens the name it was given.
 */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_string_copy.h"

pmix_ptl_dir_verdict_t pmix_ptl_base_judge_dir(uid_t owner, mode_t mode, bool last, uid_t euid,
                                               bool owner_unmapped, bool upg)
{
    bool trusted = (0 == owner || euid == owner || owner_unmapped);
    bool only_owner = (0 == (mode & S_IWOTH)) && (0 == (mode & S_IWGRP) || upg);
    bool sticky = (0 != (mode & S_ISVTX));

    if (last) {
        /* whoever owns it, if nobody else can write it */
        if (only_owner) {
            return PMIX_PTL_DIR_OK;
        }
        /* else as a directory above it: /tmp itself */
        if (trusted && sticky) {
            return PMIX_PTL_DIR_OK;
        }
        return PMIX_PTL_DIR_WRITABLE;
    }
    if (!trusted) {
        return PMIX_PTL_DIR_OWNER;
    }
    if (only_owner || sticky) {
        return PMIX_PTL_DIR_OK;
    }
    return PMIX_PTL_DIR_WRITABLE;
}

bool pmix_ptl_base_private_group(uid_t owner, gid_t group)
{
    struct passwd pw, *pwp = NULL;
    struct group gr, *grp = NULL;
    char *pbuf = NULL, *gbuf = NULL;
    long len;
    size_t n;
    bool ok = false;

    len = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (0 >= len) {
        len = 16384;
    }
    pbuf = (char *) malloc((size_t) len);
    if (NULL == pbuf || 0 != getpwuid_r(owner, &pw, pbuf, (size_t) len, &pwp) || NULL == pwp) {
        goto done;
    }
    len = sysconf(_SC_GETGR_R_SIZE_MAX);
    if (0 >= len) {
        len = 16384;
    }
    gbuf = (char *) malloc((size_t) len);
    if (NULL == gbuf || 0 != getgrgid_r(group, &gr, gbuf, (size_t) len, &grp) || NULL == grp) {
        goto done;
    }
    /* every member listed is the owner - and the owner is in it, as a
     * member or by its primary group */
    ok = (pw.pw_gid == group);
    for (n = 0; NULL != gr.gr_mem && NULL != gr.gr_mem[n]; n++) {
        if (0 != strcmp(gr.gr_mem[n], pw.pw_name)) {
            ok = false;
            goto done;
        }
        ok = true;
    }

done:
    free(pbuf);
    free(gbuf);
    return ok;
}

/* an owner the kernel shows from outside our user namespace - made by the
 * host, or the container's setup, so counted as root */
static bool unmapped(uid_t owner)
{
    uint32_t out;

    return PMIX_ERR_NOT_FOUND == pmix_util_id_to_parent("/proc/self/uid_map", (uint32_t) owner,
                                                        &out);
}

/* A directory of the path that could not be judged: it is there, but
 * the path could not be resolved or the directory examined. Reported as
 * an unsafe one is, and refused unless warn */
static bool unresolved(const char *what, const char *tmpdir, const char *dir, int err, bool warn)
{
    if (warn) {
        pmix_show_help("help-ptl-base.txt", "tmpdir-unresolved-warn", true, what, tmpdir, dir,
                       strerror(err), err);
    } else {
        pmix_show_help("help-ptl-base.txt", "tmpdir-unresolved", true, what, tmpdir, dir,
                       strerror(err), err);
    }
    return warn;
}

/* judge a directory by its stat. *why is set to say what is wrong with
 * one that fails */
static bool dir_ok(const struct stat *st, bool last, const char **why)
{
    pmix_ptl_dir_verdict_t v;

    v = pmix_ptl_base_judge_dir(st->st_uid, st->st_mode, last, geteuid(), unmapped(st->st_uid),
                                0 != (st->st_mode & S_IWGRP) &&
                                    pmix_ptl_base_private_group(st->st_uid, st->st_gid));
    if (PMIX_PTL_DIR_OK == v) {
        return true;
    }
    *why = (PMIX_PTL_DIR_OWNER == v) ? "not owned by root or this server's user"
                                     : "others may write it, and it is not sticky";
    return false;
}

/* judge one directory of the path, reporting a failure */
static bool check_dir(const char *what, const char *tmpdir, const char *dir, bool last, bool warn)
{
    struct stat st;
    const char *why = NULL;

    if (0 != lstat(dir, &st)) {
        if (ENOENT == errno) {
            /* gone already: nothing here to judge */
            return true;
        }
        /* there, but we cannot see what it is */
        return unresolved(what, tmpdir, dir, errno, warn);
    }
    if (dir_ok(&st, last, &why)) {
        return true;
    }
    if (warn) {
        pmix_show_help("help-ptl-base.txt", "tmpdir-unsafe-warn", true, what, tmpdir, dir,
                       (unsigned long) st.st_uid, (unsigned) (st.st_mode & 07777), why);
    } else {
        pmix_show_help("help-ptl-base.txt", "tmpdir-unsafe", true, what, tmpdir, dir,
                       (unsigned long) st.st_uid, (unsigned) (st.st_mode & 07777), why);
    }
    return false;
}

/* check one tmpdir; reports and returns false on the first directory of
 * its path that fails */
static bool check_one(const char *what, const char *tmpdir, bool warn)
{
    char *resolved, *found, *p;
    bool exists = true, ok;
    size_t i;

    /* the path as it is, links resolved - as OpenSSH does. One that is not
     * there yet is made by us below the deepest part that is, and that
     * part is judged as a directory above it */
    found = strdup(tmpdir);
    if (NULL == found) {
        return unresolved(what, tmpdir, tmpdir, ENOMEM, warn);
    }
    while (NULL == (resolved = realpath(found, NULL))) {
        const int err = errno;

        p = strrchr(found, '/');
        if (ENOENT != err || NULL == p) {
            /* a path that cannot be resolved - a loop of links, a
             * directory we may not search, a name too long - is not one
             * we can judge, and nor is a relative one that is not there */
            ok = unresolved(what, tmpdir, found, err, warn);
            free(found);
            return ok;
        }
        exists = false;
        if (p == found) {
            /* only the root is there */
            resolved = strdup("/");
            if (NULL == resolved) {
                free(found);
                return unresolved(what, tmpdir, tmpdir, ENOMEM, warn);
            }
            break;
        }
        *p = '\0';
    }
    free(found);

    if (0 == strcmp(resolved, "/")) {
        free(resolved);
        return check_dir(what, tmpdir, "/", exists, warn);
    }
    if (!check_dir(what, tmpdir, "/", false, warn)) {
        free(resolved);
        return false;
    }
    /* each directory below the root, the last being the tmpdir itself */
    for (i = 1; '\0' != resolved[i]; i++) {
        if ('/' != resolved[i]) {
            continue;
        }
        resolved[i] = '\0';
        if (!check_dir(what, tmpdir, resolved, false, warn)) {
            free(resolved);
            return false;
        }
        resolved[i] = '/';
    }
    ok = check_dir(what, tmpdir, resolved, exists, warn);
    free(resolved);
    return ok;
}

/* ptl_base_tmpdir_check: whether to check at all, and whether a failure is
 * only reported. False, having said so, for a value that is none of the
 * three */
static bool read_setting(bool *check, bool *warn)
{
    const char *val = pmix_ptl_base.tmpdir_check;

    *check = true;
    *warn = false;
    if (NULL == val || 0 == strcmp(val, "refuse")) {
        return true;
    }
    if (0 == strcmp(val, "warn")) {
        *warn = true;
        return true;
    }
    if (0 == strcmp(val, "silent")) {
        *check = false;
        return true;
    }
    pmix_show_help("help-ptl-base.txt", "tmpdir-check-bad", true, val);
    return false;
}

pmix_status_t pmix_ptl_base_check_tmpdirs(void)
{
    bool check, warn, ok = true;

    if (!read_setting(&check, &warn)) {
        return PMIX_ERR_SILENT;
    }
    if (!check) {
        return PMIX_SUCCESS;
    }
    if (NULL != pmix_ptl_base.session_tmpdir) {
        ok = check_one("session", pmix_ptl_base.session_tmpdir, warn);
    }
    if (ok && NULL != pmix_ptl_base.system_tmpdir &&
        (NULL == pmix_ptl_base.session_tmpdir ||
         0 != strcmp(pmix_ptl_base.system_tmpdir, pmix_ptl_base.session_tmpdir))) {
        ok = check_one("system", pmix_ptl_base.system_tmpdir, warn);
    }
    return (ok || warn) ? PMIX_SUCCESS : PMIX_ERR_SILENT;
}

/* the most symbolic links followed on one path, as Linux has it */
#define MAX_LINKS 40

/* open the directory `name` in `dirfd`, a link at the name not followed */
static int open_dir_at(int dirfd, const char *name)
{
    int fd;

    fd = openat(dirfd, name, PMIX_O_TRAVERSE | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
    if (0 <= fd && 0 == PMIX_O_CLOEXEC) {
        (void) pmix_fd_set_cloexec(fd);
    }
    return fd;
}

/* `head`/`tail` in memory of its own, or errno set and NULL */
static char *join(const char *head, const char *tail)
{
    char *path = NULL;

    if (0 > pmix_asprintf(&path, "%s/%s", head, tail)) {
        errno = ENOMEM;
        return NULL;
    }
    return path;
}

int pmix_ptl_base_open_safe_dir(const char *dir, pmix_ptl_unsafe_dir_t *bad)
{
    char buf[PMIX_PATH_MAX], *rest, *next, *comp, *at = NULL, *p;
    struct stat st;
    int fd = -1, nfd, nlinks = 0, save;
    ssize_t n;

    memset(bad, 0, sizeof(*bad));
    /* a relative path starts from the directory we are in, whose own path
     * is walked with it */
    if ('/' == dir[0]) {
        rest = strdup(dir);
    } else {
        rest = (NULL == getcwd(buf, sizeof(buf))) ? NULL : join(buf, dir);
    }
    if (NULL == rest) {
        return -1;
    }
    next = rest;
    /* `at` is where `fd` is, for a message: no link is ever part of it */
    at = strdup("");
    fd = (NULL == at) ? -1 : open_dir_at(AT_FDCWD, "/");
    if (0 > fd || 0 != fstat(fd, &st)) {
        goto fail;
    }
    if (!dir_ok(&st, false, &bad->why)) {
        goto unsafe;
    }

    while (true) {
        while ('/' == *next) {
            ++next;
        }
        if ('\0' == *next) {
            break;
        }
        comp = next;
        next += strcspn(next, "/");
        if ('\0' != *next) {
            *next++ = '\0';
        }
        if (0 == strcmp(comp, ".")) {
            continue;
        }
        nfd = open_dir_at(fd, comp);
        if (0 <= nfd) {
            close(fd);
            fd = nfd;
            if (0 == strcmp(comp, "..")) {
                p = strrchr(at, '/');
                if (NULL != p) {
                    *p = '\0';
                }
            } else {
                p = join(at, comp);
                if (NULL == p) {
                    goto fail;
                }
                free(at);
                at = p;
            }
            if (0 != fstat(fd, &st)) {
                goto fail;
            }
            if (!dir_ok(&st, false, &bad->why)) {
                goto unsafe;
            }
            continue;
        }

        /* not a directory: a link to follow, or the end of the walk */
        save = errno;
        if (0 != fstatat(fd, comp, &st, AT_SYMLINK_NOFOLLOW) || !S_ISLNK(st.st_mode)) {
            errno = save;
            goto fail;
        }
        if (0 != st.st_uid && geteuid() != st.st_uid && !unmapped(st.st_uid)) {
            bad->why = "a symbolic link not owned by root or this server's user";
            p = join(at, comp);
            if (NULL == p) {
                bad->why = NULL;
                goto fail;
            }
            free(at);
            at = p;
            goto unsafe;
        }
        if (MAX_LINKS < ++nlinks) {
            errno = ELOOP;
            goto fail;
        }
        n = readlinkat(fd, comp, buf, sizeof(buf) - 1);
        if (0 >= n) {
            goto fail;
        }
        if ((ssize_t) sizeof(buf) - 1 == n) {
            errno = ENAMETOOLONG;
            goto fail;
        }
        buf[n] = '\0';
        /* what it leads to, then what was left */
        p = join(buf, next);
        if (NULL == p) {
            goto fail;
        }
        free(rest);
        rest = next = p;
        if ('/' == buf[0]) {
            /* from the root again, which has been judged */
            nfd = open_dir_at(AT_FDCWD, "/");
            if (0 > nfd) {
                goto fail;
            }
            close(fd);
            fd = nfd;
            at[0] = '\0';
        }
    }
    free(at);
    free(rest);
    return fd;

unsafe:
    bad->uid = st.st_uid;
    bad->mode = st.st_mode & 07777;
    pmix_string_copy(bad->path, ('\0' == at[0]) ? "/" : at, sizeof(bad->path));
    errno = EPERM;

fail:
    save = errno;
    if (0 <= fd) {
        close(fd);
    }
    free(at);
    free(rest);
    errno = save;
    return -1;
}

int pmix_ptl_base_open_report_file(const char *path, int flags, mode_t mode, pmix_status_t *status)
{
    pmix_ptl_unsafe_dir_t bad;
    const char *base;
    char *dir;
    bool check, warn;
    int dirfd, fd, save;

    *status = PMIX_ERR_FILE_OPEN_FAILURE;
    if (!read_setting(&check, &warn)) {
        *status = PMIX_ERR_SILENT;
        return -1;
    }
    base = strrchr(path, '/');
    base = (NULL == base) ? path : base + 1;
    if (0 != geteuid() || !check || '\0' == *base) {
        fd = pmix_os_dirpath_open_file(path, flags, mode);
        goto done;
    }

    /* the directory: "" for a bare name is the one we are in */
    dir = strdup(path);
    if (NULL == dir) {
        *status = PMIX_ERR_NOMEM;
        return -1;
    }
    /* leave the separator, so that "/name" is in "/" */
    dir[base - path] = '\0';
    dirfd = pmix_ptl_base_open_safe_dir(dir, &bad);
    save = errno;
    free(dir);
    if (0 > dirfd) {
        if (NULL == bad.why) {
            /* not there, or not one we can open */
            errno = save;
            return -1;
        }
        if (warn) {
            pmix_show_help("help-ptl-base.txt", "report-dir-unsafe-warn", true, path, bad.path,
                           (unsigned long) bad.uid, (unsigned) bad.mode, bad.why);
            fd = pmix_os_dirpath_open_file(path, flags, mode);
            goto done;
        }
        pmix_show_help("help-ptl-base.txt", "report-dir-unsafe", true, path, bad.path,
                       (unsigned long) bad.uid, (unsigned) bad.mode, bad.why);
        *status = PMIX_ERR_SILENT;
        return -1;
    }
    fd = openat(dirfd, base, flags | O_NOFOLLOW | PMIX_O_CLOEXEC, mode);
    save = errno;
    close(dirfd);
    if (0 <= fd && 0 == PMIX_O_CLOEXEC) {
        (void) pmix_fd_set_cloexec(fd);
    }
    errno = save;

done:
    if (0 <= fd) {
        *status = PMIX_SUCCESS;
    }
    return fd;
}
