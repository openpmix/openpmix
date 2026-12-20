/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2015-2017 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "pmix_config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif /* HAVE_UNISTD_H */
#include <stdlib.h>
#if HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif /* HAVE_SYS_STAT_H */
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif /* HAVE_SYS_TYPES_H */
#ifdef HAVE_DIRENT_H
#    include <dirent.h>
#endif /* HAVE_DIRENT_H */

#include "pmix_common.h"
#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_os_path.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_runas.h"
#include "src/util/pmix_show_help.h"

static const char path_sep[] = PMIX_PATH_SEP;

/* The flag that opens a directory for *traversal* rather than for
 * reading it.
 *
 * The whole point of the walk below is to hold a descriptor on every
 * component, and a plain O_RDONLY would demand the read bit on each of
 * them - which would refuse a traverse-only (0711) intermediate
 * directory that the old path-based code handled without complaint.
 * POSIX.1-2008 spells the "execute permission is enough" open O_SEARCH;
 * Linux spells the same idea O_PATH. Both yield a descriptor that
 * openat()/mkdirat()/fstatat()/unlinkat() accept as their dirfd, which
 * is all we ask of an intermediate. Where neither exists we fall back
 * to O_RDONLY and accept the stricter requirement. */
#if defined(O_SEARCH)
#    define PMIX_O_TRAVERSE O_SEARCH
#elif defined(O_PATH)
#    define PMIX_O_TRAVERSE O_PATH
#else
#    define PMIX_O_TRAVERSE O_RDONLY
#endif

/* Close-on-exec at open time where the platform can do it
 * (PMIX_O_CLOEXEC, from pmix_fd.h), so there is no window in which
 * another thread's fork/exec inherits the descriptor. Elsewhere
 * pmix_os_dirpath_create_file() sets it immediately after. */

static int openat_and_close(int dirfd, const char *name, int flags, mode_t mode)
{
    int fd, save;

    fd = openat(dirfd, name, flags | O_NOFOLLOW | PMIX_O_CLOEXEC, mode);
    save = errno;
    close(dirfd);
    errno = save;
    return fd;
}

/**
 * Copy a path without its trailing separators, keeping a lone root
 * separator.
 *
 * A trailing separator makes the kernel resolve the final component as
 * a directory, following a symlink there to do it - and O_NOFOLLOW does
 * not stop that: open("link/", O_DIRECTORY | O_NOFOLLOW) opens the
 * link's target on both Linux and macOS. Every entry point below that
 * refuses a symlink at the final component of a whole path therefore
 * has to drop the separators first, or "link/" walks straight past the
 * refusal.
 *
 * @retval NULL on allocation failure
 */
static char *dirpath_strip_trailing_seps(const char *path)
{
    char *copy;
    size_t len;

    copy = strdup(path);
    if (NULL == copy) {
        return NULL;
    }
    len = strlen(copy);
    while (1 < len && path_sep[0] == copy[len - 1]) {
        copy[--len] = '\0';
    }
    return copy;
}

/**
 * Open the trusted root a walk starts from.
 *
 * The prefix PMIx is handed - $TMPDIR, PMIX_NSDIR, a user-named output
 * directory - is taken as given: somebody chose it, and this library is
 * in no position to second-guess it. So it is resolved the ordinary way,
 * symlinks and all. That is not a concession: on macOS /tmp, /var and
 * /etc are root-owned symlinks into /private, so the default PMIx
 * temporary directory reaches its contents through one, and a walk that
 * declined a link at every component would decline the platform.
 *
 * PMIX_O_TRAVERSE asks only for the execute bit, so a traverse-only
 * (e.g. 0711) root still works where a plain O_RDONLY would be declined.
 */
static int open_trusted_root(const char *root)
{
    if (NULL == root || '\0' == root[0]) {
        errno = EINVAL;
        return -1;
    }
    return open(root, PMIX_O_TRAVERSE | O_DIRECTORY | PMIX_O_CLOEXEC);
}

/**
 * Decide whether a directory found already sitting at a name PMIx
 * composed is one this process may use.
 *
 * Every component below the trusted root is named by PMIx itself -
 * <nspace>/rank.N, the levels an output pattern expands to - so one that
 * is already there should be ours: made by an earlier rank or an earlier
 * run of this user. One with the right name and another owner is at best
 * left over from someone else's job, and it is not used. The mode is not
 * examined: a user may well have opened their own output up to their
 * group.
 *
 * The check is made through the descriptor just opened on the component,
 * so what is checked is what the walk goes on to use. The root is the
 * caller's and is not examined - it may well be a shared directory, or
 * the system tmpdir.
 *
 * On refusal the user has been told why, and *reported is set.
 */
static bool dirpath_is_ours(int fd, const char *root, char **parts, int last,
                            bool *reported)
{
    struct stat buf;
    char *name, *tmp;
    int j;

    if (0 != fstat(fd, &buf)) {
        return false;
    }
    if (buf.st_uid == geteuid()) {
        return true;
    }
    /* name the component for the user: the root plus the levels
     * walked so far */
    name = strdup(root);
    for (j = 0; NULL != name && j <= last; j++) {
        tmp = NULL;
        if (0 > pmix_asprintf(&tmp, "%s%s%s", name, path_sep, parts[j])) {
            tmp = NULL;
        }
        free(name);
        name = tmp;
    }
    pmix_show_help("help-pmix-util.txt", "dir-owner", true,
                   (NULL == name) ? parts[last] : name,
                   (unsigned long) buf.st_uid, (unsigned long) geteuid());
    free(name);
    if (NULL != reported) {
        *reported = true;
    }
    return false;
}

/**
 * Walk `tail` beneath the descriptor `fd`, one component at a time,
 * refusing a symlink at each. Takes ownership of fd.
 *
 * `create` decides whether a missing component is an error or is made.
 * The last component is opened with `last_flags`; the ones above it need
 * only be traversable.
 *
 * This is the half that O_NOFOLLOW cannot do on its own. O_NOFOLLOW
 * covers the last component of a name and nothing else - every component
 * before it is resolved in the ordinary way - so a symlink at any of the
 * directories PMIx is building through sends everything underneath it
 * somewhere the caller did not name, and the check on the final
 * component cannot notice, since it is applied on the far side of that.
 * Each step here is an openat()/mkdirat() against a descriptor already
 * held, so a link anywhere along the way is declined rather than walked,
 * and the descriptor returned is bound to a directory that was reached
 * without traversing one.
 *
 * A component that was already there must also pass dirpath_is_ours();
 * one this walk created is ours by construction. `root` only names the
 * component in a refusal, and *reported says one was shown.
 */
/* The part of a path PMIx composes beneath a root names directories by
 * value - a namespace, a rank - so "." and ".." are never a component it
 * means: ".." would leave the root it was asked to stay under. */
static bool dot_component(const char *name)
{
    return (0 == strcmp(name, ".") || 0 == strcmp(name, ".."));
}

static int walk_tail(int fd, const char *root, const char *tail, bool create,
                     mode_t mode, int last_flags, bool *last_existed,
                     bool *reported)
{
    char **parts;
    int next, i, len, save;
    bool existed;

    if (NULL != last_existed) {
        *last_existed = false;
    }
    parts = PMIx_Argv_split(tail, path_sep[0]);
    if (NULL == parts) {
        /* nothing but separators: the caller means the root itself */
        close(fd);
        errno = EINVAL;
        return -1;
    }
    len = PMIx_Argv_count(parts);

    for (i = 0; i < len; ++i) {
        if (dot_component(parts[i])) {
            close(fd);
            PMIx_Argv_free(parts);
            errno = EINVAL;
            return -1;
        }
        existed = !create;
        if (create) {
            if (0 != mkdirat(fd, parts[i], mode)) {
                if (EEXIST != errno) {
                    save = errno;
                    close(fd);
                    PMIx_Argv_free(parts);
                    errno = save;
                    return -1;
                }
                existed = true;
                if (NULL != last_existed && (len - 1) == i) {
                    *last_existed = true;
                }
            }
        }
        next = openat(fd, parts[i],
                      (((len - 1) == i) ? last_flags : PMIX_O_TRAVERSE)
                          | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
        save = errno;
        close(fd);
        if (0 > next) {
            PMIx_Argv_free(parts);
            errno = save;
            return -1;
        }
        fd = next;
        if (existed && !dirpath_is_ours(fd, root, parts, i, reported)) {
            close(fd);
            PMIx_Argv_free(parts);
            errno = EPERM;
            return -1;
        }
    }
    PMIx_Argv_free(parts);
    return fd;
}

int pmix_os_dirpath_create_under(const char *root, const char *tail,
                                 const mode_t mode)
{
    int fd, rc;
    bool last_existed = false, reported = false;
    struct stat buf;

    if (NULL == root || NULL == tail || '\0' == tail[0]) {
        return PMIX_ERR_BAD_PARAM;
    }

    fd = open_trusted_root(root);
    if (0 > fd) {
        pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                       root, PMIX_RUNAS_STRERROR(errno));
        return PMIX_ERR_SILENT;
    }
    /* the final component is opened O_RDONLY because its mode may have
     * to be adjusted through this descriptor; fchmod() is not available
     * on the traverse-only kind */
    fd = walk_tail(fd, root, tail, true, mode, O_RDONLY, &last_existed, &reported);
    if (0 > fd) {
        if (!reported) {
            pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                           tail, PMIX_RUNAS_STRERROR(errno));
        }
        return PMIX_ERR_SILENT;
    }

    /* The caller is going to use the final directory, so it has to carry
     * at least the mode asked for. Everything above it needs only to be
     * traversable, and a traverse-only intermediate is legitimate.
     *
     * A failed chmod is tolerated: whether the caller can put files here
     * is settled by the caller creating one, and the kernel re-runs that
     * check at open() time regardless. Asking first and acting on the
     * answer afterwards is the very race this is written to avoid. */
    if (0 == fstat(fd, &buf) && mode != (mode & buf.st_mode)) {
        if (0 != fchmod(fd, buf.st_mode | mode)) {
            pmix_output_verbose(2, pmix_globals.debug_output,
                                "PATH %s/%s ALREADY EXISTS AND CHMOD FAILED: %s",
                                root, tail, PMIX_RUNAS_STRERROR(errno));
        }
    }
    rc = last_existed ? PMIX_ERR_EXISTS : PMIX_SUCCESS;
    close(fd);
    return rc;
}

int pmix_os_dirpath_open_dir_under(const char *root, const char *tail, const mode_t mode,
                                   bool *created)
{
    int fd;
    bool last_existed = false, reported = false;

    if (NULL != created) {
        *created = false;
    }
    if (NULL == root || NULL == tail || '\0' == tail[0]) {
        errno = EINVAL;
        return -1;
    }
    fd = open_trusted_root(root);
    if (0 > fd) {
        pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                       root, PMIX_RUNAS_STRERROR(errno));
        errno = EPERM;
        return -1;
    }
    fd = walk_tail(fd, root, tail, true, mode, PMIX_O_TRAVERSE, &last_existed, &reported);
    if (0 > fd) {
        const int err = errno;

        if (!reported) {
            pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                           tail, PMIX_RUNAS_STRERROR(err));
        }
        errno = err;
        return -1;
    }
    if (NULL != created) {
        *created = !last_existed;
    }
    return fd;
}

int pmix_os_dirpath_chgrp_under(const char *root, const char *tail, gid_t gid)
{
    char **parts;
    int fd, next, i, len, save;
    struct stat buf;

    if (NULL == tail || '\0' == tail[0]) {
        errno = EINVAL;
        return -1;
    }
    fd = open_trusted_root(root);
    if (0 > fd) {
        return -1;
    }
    parts = PMIx_Argv_split(tail, path_sep[0]);
    if (NULL == parts) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    len = PMIx_Argv_count(parts);
    for (i = 0; i < len; ++i) {
        if (dot_component(parts[i])) {
            close(fd);
            PMIx_Argv_free(parts);
            errno = EINVAL;
            return -1;
        }
        /* opened for reading, not only to traverse: fchown() is not
         * available on the traverse-only kind */
        next = openat(fd, parts[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
        save = errno;
        close(fd);
        if (0 > next) {
            PMIx_Argv_free(parts);
            errno = save;
            return -1;
        }
        fd = next;
        /* only what this process owns - which is what it created */
        if (0 == fstat(fd, &buf) && buf.st_uid == geteuid() && buf.st_gid != gid) {
            if (0 != fchown(fd, (uid_t) -1, gid)) {
                pmix_output_verbose(2, pmix_globals.debug_output,
                                    "PATH %s/%s: SETTING GROUP FAILED: %s",
                                    root, parts[i], PMIX_RUNAS_STRERROR(errno));
            }
        }
    }
    PMIx_Argv_free(parts);
    close(fd);
    return 0;
}

int pmix_os_dirpath_open_file_under(const char *root, const char *tail,
                                    int flags, mode_t mode)
{
    char *dir;
    const char *base;
    int fd, save;

    if (NULL == root || NULL == tail || '\0' == tail[0]) {
        errno = EINVAL;
        return -1;
    }

    fd = open_trusted_root(root);
    if (0 > fd) {
        return -1;
    }

    base = strrchr(tail, path_sep[0]);
    if (NULL == base) {
        /* the file sits directly in the root */
        base = tail;
        if (dot_component(base)) {
            close(fd);
            errno = EINVAL;
            return -1;
        }
    } else {
        dir = (char *) malloc((size_t) (base - tail) + 1);
        if (NULL == dir) {
            close(fd);
            errno = ENOMEM;
            return -1;
        }
        memcpy(dir, tail, (size_t) (base - tail));
        dir[base - tail] = '\0';
        ++base;
        if ('\0' == base[0] || dot_component(base)) {
            free(dir);
            close(fd);
            errno = ('\0' == base[0]) ? EISDIR : EINVAL;
            return -1;
        }
        fd = walk_tail(fd, root, dir, false, 0, PMIX_O_TRAVERSE, NULL, NULL);
        save = errno;
        free(dir);
        if (0 > fd) {
            errno = save;
            return -1;
        }
    }

    fd = openat_and_close(fd, base, flags, mode);
    return fd;
}

/* Open the directory that holds `path` and point *base at its final
 * component. The directory is trusted, so it is resolved the ordinary
 * way. A bare filename answers AT_FDCWD, which the caller must not close.
 * PMIX_O_TRAVERSE asks only for the execute bit, so a traverse-only
 * (e.g. 0711) directory still works - which a plain O_RDONLY would
 * refuse. */
static int open_parent(const char *path, const char **base)
{
    char *dir;
    int dirfd, save;

    if (NULL == path || '\0' == path[0]) {
        errno = EINVAL;
        return -1;
    }

    *base = strrchr(path, path_sep[0]);
    if (NULL == *base) {
        /* a bare filename in the current directory */
        *base = path;
        return AT_FDCWD;
    }
    if (*base == path) {
        dir = strdup(path_sep);
    } else {
        dir = (char *) malloc((size_t) (*base - path) + 1);
        if (NULL != dir) {
            memcpy(dir, path, (size_t) (*base - path));
            dir[*base - path] = '\0';
        }
    }
    if (NULL == dir) {
        errno = ENOMEM;
        return -1;
    }
    ++(*base);
    if ('\0' == (*base)[0]) {
        /* the name ended in a separator, so it names no file */
        free(dir);
        errno = EISDIR;
        return -1;
    }

    dirfd = open(dir, PMIX_O_TRAVERSE | O_DIRECTORY | PMIX_O_CLOEXEC);
    save = errno;
    free(dir);
    errno = save;
    return dirfd;
}

static void close_parent(int dirfd)
{
    int save;

    if (AT_FDCWD != dirfd) {
        save = errno;
        close(dirfd);
        errno = save;
    }
}

/**
 * Open a file, declining a symlink at the file itself.
 *
 * O_NOFOLLOW protects the LAST component of a path and nothing else -
 * every component before it is resolved in the ordinary way, symlinks
 * included. That split is deliberate here rather than a shortcoming:
 *
 *   - The *leaf* is a name PMIx composes out of its own naming scheme.
 *     A symlink at that name is not something this library put there,
 *     and following it would land the operation on some unrelated file,
 *     so O_NOFOLLOW declines it. Pass O_EXCL alongside O_CREAT where the
 *     name is created fresh, which declines anything already there
 *     rather than only a link.
 *
 *   - The *directory* is handed to PMIx by the system or the admin -
 *     $TMPDIR, PMIX_NSDIR, a user-named output directory - and symlinks
 *     along it are ordinary and legitimate. On macOS /tmp, /var and /etc
 *     are all root-owned symlinks into /private, so the default PMIx
 *     temporary directory reaches its leaf through one. Refusing those
 *     would refuse the platform.
 *
 * The directory half is handled by pmix_os_dirpath_open_file_under(),
 * where the caller names the prefix it was given and only the part PMIx
 * composes beneath it is walked. Use that one wherever PMIx composes a
 * directory name of its own; this one where it composes only the leaf.
 *
 * @param path  The file to open.
 * @param flags open(2) flags. O_NOFOLLOW and O_CLOEXEC are added.
 * @param mode  open(2) mode, used only when creating.
 * @retval >=0  A descriptor on the file. The caller closes it.
 * @retval -1   errno says why.
 */
int pmix_os_dirpath_open_file(const char *path, int flags, mode_t mode)
{
    const char *base = NULL;
    int dirfd, fd;

    dirfd = open_parent(path, &base);
    if (AT_FDCWD != dirfd && 0 > dirfd) {
        return -1;
    }
    fd = openat(dirfd, base, flags | O_NOFOLLOW | PMIX_O_CLOEXEC, mode);
    close_parent(dirfd);
    return fd;
}

/* The create-and-reclaim-once loop, relative to a directory already
 * held. `cbname` is what the reclaim callback is handed: the caller's
 * full path when it came in through pmix_os_dirpath_create_file(), the
 * bare name when through pmix_os_dirpath_create_file_at(). */
static int create_file_at(int dirfd, const char *name, const char *cbname,
                          int flags, mode_t mode,
                          pmix_os_dirpath_reclaim_fn_t reclaim, void *cbdata)
{
    int fd, pass;

    for (pass = 0;; pass++) {
        fd = openat(dirfd, name,
                    flags | O_CREAT | O_EXCL | O_NOFOLLOW | PMIX_O_CLOEXEC, mode);
        if (0 <= fd) {
            if (0 == PMIX_O_CLOEXEC) {
                (void) pmix_fd_set_cloexec(fd);
            }
            return fd;
        }
        if (EEXIST != errno) {
            return -1;
        }
        if (0 < pass) {
            /* cleared once and taken again - by someone creating it now */
            return -1;
        }
        if (NULL != reclaim) {
            if (!reclaim(cbname, cbdata)) {
                errno = EEXIST;
                return -1;
            }
        } else if (0 != unlinkat(dirfd, name, 0) && ENOENT != errno) {
            /* someone else removing it first is fine; anything else is not */
            return -1;
        }
    }
}

int pmix_os_dirpath_create_file(const char *path, int flags, mode_t mode,
                                pmix_os_dirpath_reclaim_fn_t reclaim,
                                void *cbdata)
{
    const char *base = NULL;
    int dirfd, fd;

    dirfd = open_parent(path, &base);
    if (AT_FDCWD != dirfd && 0 > dirfd) {
        return -1;
    }
    fd = create_file_at(dirfd, base, path, flags, mode, reclaim, cbdata);
    close_parent(dirfd);
    return fd;
}

int pmix_os_dirpath_create_file_at(int dirfd, const char *name, int flags,
                                   mode_t mode,
                                   pmix_os_dirpath_reclaim_fn_t reclaim,
                                   void *cbdata)
{
    if (0 > dirfd || NULL == name || '\0' == name[0] ||
        NULL != strchr(name, path_sep[0])) {
        errno = EINVAL;
        return -1;
    }
    return create_file_at(dirfd, name, name, flags, mode, reclaim, cbdata);
}

int pmix_os_dirpath_open_dir(const char *path)
{
    if (NULL == path || '\0' == path[0]) {
        errno = EINVAL;
        return -1;
    }
    return open(path, PMIX_O_TRAVERSE | O_DIRECTORY | PMIX_O_CLOEXEC);
}

/**
 * The named path already exists: make sure it really is a directory.
 *
 * Its mode is left exactly as it was found. Every path that reaches
 * pmix_os_dirpath_create() came from outside PMIx - $TMPDIR, the
 * system tmpdir, PMIX_SERVER_TMPDIR, a user-named output directory -
 * so an existing directory at it belongs to whoever named it, and
 * its permissions are theirs to set. A directory that lacks the
 * requested bits is still usable by its owner, and whether anyone
 * else can reach what we put in it is its owner's decision.
 *
 * The check is done through a descriptor rather than by path.
 *
 * O_DIRECTORY: a plain file sitting at the requested name is an error
 * rather than something we report as usable.
 *
 * A symlink at the final component is followed only when it is ours or
 * root's. Following one points every subsequent operation at the link's
 * *target*, which whoever made the link chose - and a predictable name
 * under a world-writable root such as /tmp can be made by anyone. But
 * the path itself came from outside PMIx, and a link its owner set up
 * is as much theirs to name as a directory would be: TMPDIR=/tmp on
 * macOS, where /tmp is root's link into /private, or a user's own link
 * to a scratch filesystem. Refusing those refused every server started
 * with such a TMPDIR. In a sticky directory nobody else can replace a
 * link that is ours or root's.
 *
 * The link is recognized with lstat(), not by the errno the
 * O_NOFOLLOW open fails with: platforms do not agree on that - ENOTDIR
 * on Linux and macOS once O_DIRECTORY is given, EMLINK on FreeBSD -
 * and neither reads as "this is a symbolic link".
 *
 * Note that we deliberately do not ask whether the directory is
 * writable. Whether the caller can put files here is settled by the
 * caller actually creating one; testing for permission first and
 * acting on the answer afterwards is itself a time-of-check /
 * time-of-use race, and one that access()/faccessat() cannot avoid
 * no matter which uid they resolve against.
 *
 * @retval PMIX_SUCCESS       It is a directory.
 * @retval PMIX_ERR_NOT_FOUND It vanished under us. No error has been
 *                            displayed; the caller is expected to
 *                            retry or report.
 * @retval PMIX_ERR_SILENT    Refused; an error has been displayed.
 */
static int dirpath_check_existing(const char *path, const mode_t mode)
{
    struct stat buf;
    int fd, save;

    fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
    if (0 > fd && ENOENT != errno) {
        save = errno;
        if (0 == lstat(path, &buf) && S_ISLNK(buf.st_mode)) {
            if (geteuid() != buf.st_uid && 0 != buf.st_uid) {
                pmix_show_help("help-pmix-util.txt", "dir-symlink-owner", true, path,
                               (unsigned long) buf.st_uid, (unsigned long) geteuid());
                return PMIX_ERR_SILENT;
            }
            fd = open(path, O_RDONLY | O_DIRECTORY | PMIX_O_CLOEXEC);
        } else {
            errno = save;
        }
    }
    if (0 > fd) {
        if (ENOENT == errno) {
            return PMIX_ERR_NOT_FOUND;
        }
        /* a plain file, or a link of ours to something that is not a
         * directory: something other than a directory is occupying the
         * name we were asked to create */
        pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                       path, PMIX_RUNAS_STRERROR(errno));
        return PMIX_ERR_SILENT;
    }

    /* say so when the mode falls short of what was asked for, since
     * the caller may be counting on it - but leave it alone */
    if (0 == fstat(fd, &buf) && mode != (mode & buf.st_mode)) {
        pmix_output_verbose(2, pmix_globals.debug_output,
                            "PATH %s ALREADY EXISTS WITH MODE %04o, NOT %04o - USING IT AS GIVEN",
                            path, (unsigned) (buf.st_mode & 07777), (unsigned) mode);
    }
    close(fd);
    return PMIX_SUCCESS;
}

static int dirpath_create(const char *path, const mode_t mode)
{
    char **parts, *tmp;
    int i, len;
    int ret;

    /* try to make directory */
    if (0 == mkdir(path, mode)) {
        return (PMIX_SUCCESS);
    }
    ret = errno; // preserve the error

    /* check the error */
    if (EEXIST == ret) {
        // already exists - make sure it really is a directory. Its
        // mode is the caller's business, not ours
        ret = dirpath_check_existing(path, mode);
        if (PMIX_SUCCESS == ret) {
            return PMIX_ERR_EXISTS;
        }
        if (PMIX_ERR_NOT_FOUND != ret) {
            return ret;
        }
        /* it vanished between the mkdir and the open - fall through
         * and build the tree, which will report any real error */
        ret = ENOENT;
    }
    if (ENOENT != ret) {
        // cannot create it
        pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                       path, PMIX_RUNAS_STRERROR(ret));
        return PMIX_ERR_SILENT;
    }

    /* didn't work, so now have to build our way down the tree */
    /* Split the requested path up into its individual parts */

    parts = PMIx_Argv_split(path, path_sep[0]);
    if (NULL == parts) {
        /* the path is neither empty nor made only of separators - the
         * first is screened above and the second would have answered
         * EEXIST at the mkdir - so the split is what ran out of memory.
         * Saying so matters: a zero-component walk skips the loop
         * entirely and would otherwise report success */
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

    /* Ensure to allocate enough space for tmp: the strlen of the
       incoming path + 1 (for \0).
       That bound is exact rather than generous: the assembled name has
       one separator between consecutive components, and every one of
       those was a separator in the input, so it can only ever be
       shorter than the input - repeated separators collapse, since
       PMIx_Argv_split() drops the empty fields between them. That also
       means no component is empty, which is what lets the tmp[strlen-1]
       read below be safe from the second iteration on. */

    tmp = (char *) pmix_calloc((strlen(path) + 1), sizeof(char));
    if (NULL == tmp) {
        PMIx_Argv_free(parts);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    tmp[0] = '\0';

    /* Iterate through all the subdirectory names in the path,
       building up a directory name.  Check to see if that dirname
       exists.  If it doesn't, create it. */

    len = PMIx_Argv_count(parts);
    for (i = 0; i < len; ++i) {
        if (0 == i) {
            /* If in POSIX-land, ensure that we never end a directory
               name with path_sep */

            if (path_sep[0] == path[0]) {
                strcat(tmp, path_sep);
            }
            strcat(tmp, parts[i]);
        }

        /* If it's not the first part, ensure that there's a
           preceding path_sep and then append this part */

        else {
            if (path_sep[0] != tmp[strlen(tmp) - 1]) {
                strcat(tmp, path_sep);
            }
            strcat(tmp, parts[i]);
        }

        /* Now that we have the name, try to create it */
        ret = mkdir(tmp, mode);
        if (0 == ret) {
            continue;
        }
        if (EEXIST != errno) {
            // true error
            pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                           tmp, PMIX_RUNAS_STRERROR(errno));
            PMIx_Argv_free(parts);
            free(tmp);
            return PMIX_ERR_SILENT;
        }
        /* This component already exists. Intermediate components need
         * only exist - we just have to be able to traverse them, and
         * a traverse-only (e.g. 0711) directory is legitimate. The
         * final component is the one the caller is going to use, so
         * it has to really be a directory - but someone else made it
         * while we were walking, so its mode is theirs */
        if ((len - 1) == i) {
            ret = dirpath_check_existing(tmp, mode);
            if (PMIX_SUCCESS != ret) {
                if (PMIX_ERR_NOT_FOUND == ret) {
                    pmix_show_help("help-pmix-util.txt", "mkdir-failed", true,
                                   tmp, PMIX_RUNAS_STRERROR(ENOENT));
                    ret = PMIX_ERR_SILENT;
                }
                PMIx_Argv_free(parts);
                free(tmp);
                return ret;
            }
            /* and it is not ours: say so, as the single mkdir above
             * does, so no caller takes it for one it made */
            PMIx_Argv_free(parts);
            free(tmp);
            return PMIX_ERR_EXISTS;
        }
    }

    /* All done */

    PMIx_Argv_free(parts);
    free(tmp);
    return PMIX_SUCCESS;
}

int pmix_os_dirpath_create(const char *path, const mode_t mode)
{
    char *clean;
    int ret;

    if (NULL == path) { /* protect ourselves from errors */
        return (PMIX_ERR_BAD_PARAM);
    }
    /* an empty path names nothing, and mkdir("") answers ENOENT - which
     * is the "build the tree" signal in dirpath_create(), where an empty
     * path splits to no components at all and the whole loop is skipped.
     * Left to itself that reported it had created a directory tree while
     * doing nothing whatsoever */
    if ('\0' == path[0]) {
        return (PMIX_ERR_BAD_PARAM);
    }

    /* only the fast path hands the caller's string straight to
     * dirpath_check_existing(), but every name the tree walk assembles is
     * free of trailing separators too, so strip once for all of them */
    clean = dirpath_strip_trailing_seps(path);
    if (NULL == clean) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    ret = dirpath_create(clean, mode);
    free(clean);
    return ret;
}

/**
 * Removing a directory that destroy has just emptied failed with err -
 * is that an expected outcome, or a failure to report?
 *
 * ENOENT means someone else removed it first. ENOTEMPTY (POSIX also
 * permits EEXIST for it) means something is still inside, which is
 * expected only when there is a callback that could have chosen to
 * preserve it; without one, something arrived during the walk and the
 * directory was not destroyed. Anything else means the removal really
 * failed.
 */
static bool dirpath_rmdir_error_is_benign(int err, bool have_cb)
{
    return (ENOENT == err ||
            (have_cb && (ENOTEMPTY == err || EEXIST == err)));
}

/**
 * Empty out the directory that fd refers to, and remove any
 * subdirectories under it.  Takes ownership of fd - it is closed by
 * the closedir() below before we return.
 *
 * Every entry is inspected and removed *relative to the open
 * descriptor* (fstatat/openat/unlinkat) rather than by rebuilding and
 * re-resolving its path, so no entry can be swapped between the point
 * where it is classified and the point where it is acted on: the
 * thing we looked at is always the thing we remove.
 *
 * AT_SYMLINK_NOFOLLOW and O_NOFOLLOW keep symlinks as entries to be
 * unlinked rather than paths to be followed. unlinkat() removes the
 * link itself, never its target, and an entry swapped for a symlink
 * just before we descend into it is refused by O_NOFOLLOW instead of
 * sending the recursion outside the tree we were asked to destroy.
 *
 * path is the printable path of this directory. It is used only for
 * the caller's path callback, for building child display paths, and for
 * error messages. At most one of cbfunc and atfn is given: atfn is asked
 * about each entry relative to this directory's descriptor instead.
 */
static int dirpath_destroy_at(int fd, const char *path, bool recursive,
                              pmix_os_dirpath_destroy_callback_fn_t cbfunc,
                              pmix_os_dirpath_destroy_at_callback_fn_t atfn)
{
    int rc, childfd, exit_status = PMIX_SUCCESS;
    DIR *dp;
    struct dirent *ep;
    struct stat buf, childbuf, dirbuf;
    char *filenm;

    /* the file system this directory is on: the walk stays on it */
    if (0 != fstat(fd, &dirbuf)) {
        close(fd);
        return PMIX_ERROR;
    }
    /* fdopendir() takes ownership of fd; closedir() will close it */
    dp = fdopendir(fd);
    if (NULL == dp) {
        close(fd);
        return PMIX_ERROR;
    }

    while (NULL != (ep = readdir(dp))) {
        /* skip:
         *  - . and ..
         */
        if ((0 == strcmp(ep->d_name, ".")) || (0 == strcmp(ep->d_name, ".."))) {
            continue;
        }

        /* Will the caller allow us to remove this file/directory? */
        if (NULL != cbfunc) {
            /*
             * Caller does not wish to remove this file/directory,
             * continue with the rest of the entries
             */
            if (!(cbfunc(path, ep->d_name))) {
                continue;
            }
        } else if (NULL != atfn && !atfn(dirfd(dp), ep->d_name)) {
            continue;
        }

        if (0 != fstatat(dirfd(dp), ep->d_name, &buf, AT_SYMLINK_NOFOLLOW)) {
            /* ENOENT: it went away underneath us - that typically happens
             * when one task is removing the job session dir while another
             * is still removing its own proc session dir. Anything else -
             * a directory we can read but not search, say - leaves the
             * entry where it is, and that is not success */
            if (ENOENT != errno) {
                exit_status = PMIX_ERROR;
            }
            continue;
        }

        if (!S_ISDIR(buf.st_mode)) {
            /* a plain file, or a symlink: unlinkat() removes the link
             * itself and leaves whatever it pointed at alone */
            if (0 != unlinkat(dirfd(dp), ep->d_name, 0)) {
                rc = errno;
                if (ENOENT == rc) {
                    /* someone else got there first */
                    continue;
                }
                if (EBUSY == rc) {
                    /* file system mount point or another process
                     * is using it */
                    exit_status = PMIX_ERROR;
                    continue;
                }
                // uncorrectable error
                filenm = pmix_os_path(false, path, ep->d_name, NULL);
                pmix_show_help("help-pmix-util.txt", "unlink-error", true,
                               (NULL == filenm) ? ep->d_name : filenm, PMIX_RUNAS_STRERROR(rc));
                free(filenm);
                exit_status = PMIX_ERROR;
                break;
            }
            continue;
        }

        /* it's a directory - if it is empty we can drop it right here,
         * whether or not we were asked to recurse */
        if (0 == unlinkat(dirfd(dp), ep->d_name, AT_REMOVEDIR)) {
            continue;
        }
        if (ENOENT == errno) {
            continue;
        }
        if (EBUSY == errno) {
            /* a mount point - one from this same file system, a bind
             * mount, included: what is on it is not part of the tree */
            exit_status = PMIX_ERROR;
            continue;
        }
        if (!recursive) {
            /* it isn't empty and we were not told to descend into it,
             * so we cannot honor the request */
            exit_status = PMIX_ERROR;
            continue;
        }
        if (buf.st_dev != dirbuf.st_dev) {
            /* something mounted here: what is on it is not part of the
             * tree, so leave it - and so the directory - where it is */
            exit_status = PMIX_ERROR;
            continue;
        }

        /* proceed downwards through the descriptor we already hold */
        childfd = openat(dirfd(dp), ep->d_name,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
        if (0 > childfd) {
            if (ENOENT != errno) {
                /* the entry is no longer an ordinary directory -
                 * leave it alone rather than chase it */
                exit_status = PMIX_ERROR;
            }
            continue;
        }
        /* O_NOFOLLOW declines a symlink swapped in since the fstatat(),
         * but not a different directory renamed into place - so only
         * descend into the directory that was actually classified */
        if (0 != fstat(childfd, &childbuf) ||
            childbuf.st_dev != buf.st_dev ||
            childbuf.st_ino != buf.st_ino) {
            close(childfd);
            exit_status = PMIX_ERROR;
            continue;
        }
        filenm = pmix_os_path(false, path, ep->d_name, NULL);
        if (NULL == filenm) {
            /* do not fall back to the bare entry name: that is the
             * path handed to the callback for everything below, and
             * the callback would resolve it against the current
             * working directory rather than this tree - so it would
             * judge files by whatever happens to sit there */
            close(childfd);
            exit_status = PMIX_ERR_OUT_OF_RESOURCE;
            break;
        }
        rc = dirpath_destroy_at(childfd, filenm, recursive, cbfunc, atfn);
        free(filenm);
        if (PMIX_SUCCESS != rc) {
            exit_status = rc;
            break;
        }
        /* remove the now-empty subdirectory */
        if (0 != unlinkat(dirfd(dp), ep->d_name, AT_REMOVEDIR) &&
            !dirpath_rmdir_error_is_benign(errno, NULL != cbfunc || NULL != atfn)) {
            exit_status = PMIX_ERROR;
        }
    }

    /* Done with this directory */
    closedir(dp);

    return exit_status;
}

/**
 * Destroy the directory `base` in the directory parentfd refers to.
 * expect, if given, is the directory the caller recorded: anything else
 * at the name is left alone. remove_top says whether the directory
 * itself may go once it is empty. path is its printable name.
 */
static int dirpath_destroy_under(int parentfd, const char *base, const struct stat *expect,
                                 bool recursive, bool remove_top,
                                 pmix_os_dirpath_destroy_callback_fn_t cbfunc,
                                 pmix_os_dirpath_destroy_at_callback_fn_t atfn,
                                 const char *path)
{
    int fd, exit_status;
    struct stat basebuf, buf;

    /* O_NOFOLLOW: never destroy through a symlinked base path - the
     * session directories sit under a world-writable root with
     * predictable names, and the recursive removal must not follow a
     * symbolic link at the base out of the tree it was asked to remove */
    fd = openat(parentfd, base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
    if (0 > fd) {
        return (ENOENT == errno) ? PMIX_ERR_NOT_FOUND : PMIX_ERROR;
    }
    if (0 != fstat(fd, &basebuf)) {
        close(fd);
        return PMIX_ERROR;
    }
    if (NULL != expect &&
        (basebuf.st_dev != expect->st_dev || basebuf.st_ino != expect->st_ino)) {
        /* the name leads to some other directory now */
        close(fd);
        return PMIX_ERR_NOT_FOUND;
    }

    exit_status = dirpath_destroy_at(fd, path, recursive, cbfunc, atfn);

    if (remove_top) {
        /* Only if the parent still holds the directory that was opened
         * and emptied under that name: one renamed away and replaced
         * during the walk leaves a newcomer that is not ours to remove.
         * No call removes a directory by descriptor, so a window between
         * the fstatat() and the unlinkat() remains - but it is confined
         * to the parent we hold, and unlinkat(AT_REMOVEDIR) will only
         * remove an empty directory through it */
        if (0 != fstatat(parentfd, base, &buf, AT_SYMLINK_NOFOLLOW)) {
            if (ENOENT != errno && PMIX_SUCCESS == exit_status) {
                exit_status = PMIX_ERROR;
            }
        } else if (buf.st_dev != basebuf.st_dev ||
                   buf.st_ino != basebuf.st_ino) {
            if (PMIX_SUCCESS == exit_status) {
                exit_status = PMIX_ERROR;
            }
        } else if (0 != unlinkat(parentfd, base, AT_REMOVEDIR) &&
                   !dirpath_rmdir_error_is_benign(errno, NULL != cbfunc || NULL != atfn) &&
                   PMIX_SUCCESS == exit_status) {
            exit_status = PMIX_ERROR;
        }
    }
    return exit_status;
}

/**
 * This function attempts to remove a directory along with all the
 * files in it.  If the recursive variable is non-zero, then it will
 * try to recursively remove all directories.  If provided, the
 * callback function is executed prior to the directory or file being
 * removed.  If the callback returns non-zero, then no removal is
 * done.
 */
int pmix_os_dirpath_destroy(const char *path, bool recursive,
                            pmix_os_dirpath_destroy_callback_fn_t cbfunc)
{
    int parentfd, exit_status;
    char *clean, *parent, *sep;
    const char *base;
    bool remove_top;

    if (NULL == path) { /* protect against error */
        return PMIX_ERROR;
    }

    /* Split the path into the directory holding it and its final
     * component. Trailing separators go first: "link/" would have the
     * kernel follow a symlink at the final component, O_NOFOLLOW or no */
    clean = dirpath_strip_trailing_seps(path);
    if (NULL == clean) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    sep = strrchr(clean, path_sep[0]);
    if (NULL == sep) {
        parent = strdup(".");
        base = clean;
    } else if (sep == clean) {
        parent = strdup(path_sep);
        base = sep + 1;
    } else {
        parent = (char *) malloc((size_t) (sep - clean) + 1);
        if (NULL != parent) {
            memcpy(parent, clean, (size_t) (sep - clean));
            parent[sep - clean] = '\0';
        }
        base = sep + 1;
    }
    if (NULL == parent) {
        free(clean);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    /* nothing to remove relative to a parent - the root, an empty path -
     * or a name that means somewhere else entirely */
    if ('\0' == base[0] || 0 == strcmp(base, ".") || 0 == strcmp(base, "..")) {
        free(parent);
        free(clean);
        return PMIX_ERR_BAD_PARAM;
    }

    /* Hold the parent open and do everything to the directory itself
     * relative to that descriptor: opening it now, and confirming it is
     * still the same directory before removing it at the end. Checking
     * and removing it by path would be one more check/use race. The
     * parent is only traversed, so it need not be readable. It is also
     * the part of the path that was handed to us, so it is resolved the
     * ordinary way. */
    parentfd = open(parent, PMIX_O_TRAVERSE | O_DIRECTORY | PMIX_O_CLOEXEC);
    if (0 > parentfd) {
        /* per the documented contract, a directory that does not exist is
         * reported as NOT_FOUND; any other open failure is a generic error */
        exit_status = (ENOENT == errno) ? PMIX_ERR_NOT_FOUND : PMIX_ERROR;
        free(parent);
        free(clean);
        return exit_status;
    }

    /*
     * If the directory is empty, then remove it - but leave the system
     * tmpdir alone unless we created it! (pmix_ptl_close removes the
     * directories it made through pmix_os_dirpath_destroy_at(); this
     * guards the host's own calls.)
     */
    remove_top = (NULL == pmix_server_globals.system_tmpdir ||
                  0 != strcmp(path, pmix_server_globals.system_tmpdir) ||
                  pmix_ptl_base.system_dir.created);
    exit_status = dirpath_destroy_under(parentfd, base, NULL, recursive, remove_top,
                                        cbfunc, NULL, clean);
    close(parentfd);
    free(parent);
    free(clean);
    return exit_status;
}

/* The name under which the directory parentfd refers to holds the
 * directory expect describes, or NULL if none does or the directory
 * cannot be read. Caller frees */
static char *dirpath_find_entry(int parentfd, const struct stat *expect)
{
    DIR *dp;
    struct dirent *ep;
    struct stat buf;
    char *found = NULL;
    int fd;

    fd = openat(parentfd, ".", O_RDONLY | O_DIRECTORY | PMIX_O_CLOEXEC);
    if (0 > fd) {
        return NULL;
    }
    dp = fdopendir(fd);
    if (NULL == dp) {
        close(fd);
        return NULL;
    }
    while (NULL != (ep = readdir(dp))) {
        if (0 == strcmp(ep->d_name, ".") || 0 == strcmp(ep->d_name, "..")) {
            continue;
        }
        if (0 == fstatat(dirfd(dp), ep->d_name, &buf, AT_SYMLINK_NOFOLLOW) &&
            S_ISDIR(buf.st_mode) && buf.st_dev == expect->st_dev &&
            buf.st_ino == expect->st_ino) {
            found = strdup(ep->d_name);
            break;
        }
    }
    closedir(dp);
    return found;
}

int pmix_os_dirpath_destroy_at(int parentfd, const char *name, const struct stat *expect,
                               bool recursive, pmix_os_dirpath_destroy_at_callback_fn_t cbfunc,
                               const char *display)
{
    struct stat buf;
    char *found = NULL;
    int rc;

    if (0 > parentfd || NULL == name || '\0' == name[0] || NULL != strchr(name, path_sep[0]) ||
        0 == strcmp(name, ".") || 0 == strcmp(name, "..")) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* renamed within its parent: find it there by what it is */
    if (NULL != expect &&
        (0 != fstatat(parentfd, name, &buf, AT_SYMLINK_NOFOLLOW) ||
         buf.st_dev != expect->st_dev || buf.st_ino != expect->st_ino)) {
        found = dirpath_find_entry(parentfd, expect);
        if (NULL == found) {
            return PMIX_ERR_NOT_FOUND;
        }
        name = found;
    }
    rc = dirpath_destroy_under(parentfd, name, expect, recursive, true, NULL, cbfunc,
                               (NULL == display) ? name : display);
    free(found);
    return rc;
}

bool pmix_os_dirpath_is_empty(const char *path)
{
    DIR *dp;
    struct dirent *ep;
    char *clean;
    int fd;

    if (NULL != path) { /* protect against error */
        /* O_DIRECTORY | O_NOFOLLOW to match pmix_os_dirpath_destroy():
         * the answer to this question is normally used to decide
         * whether to remove the directory, so a symlink must not be
         * able to answer on behalf of whatever it points at - and a
         * trailing separator would have the kernel follow one anyway */
        clean = dirpath_strip_trailing_seps(path);
        if (NULL == clean) {
            return false;
        }
        fd = open(clean, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | PMIX_O_CLOEXEC);
        free(clean);
        if (0 > fd) {
            return false;
        }
        /* fdopendir() takes ownership of fd; closedir() will close it */
        dp = fdopendir(fd);
        if (NULL != dp) {
            while (NULL != (ep = readdir(dp))) {
                if ((0 != strcmp(ep->d_name, ".")) && (0 != strcmp(ep->d_name, ".."))) {
                    closedir(dp);
                    return false;
                }
            }
            closedir(dp);
            return true;
        }
        close(fd);
        return false;
    }

    return true;
}

/**
 * Stale function left for PRRTE backward compatibility - see the header
 * for why it must stay a no-op.
 */
int pmix_os_dirpath_access(const char *path, const mode_t mode)
{
    PMIX_HIDE_UNUSED_PARAMS(path, mode);
    return PMIX_SUCCESS;
}
