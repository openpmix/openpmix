/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Where rendezvous files are written and looked for - see
 * docs/how-things-work/ptl.rst, "Rendezvous files".
 *
 * A server writes the files tools find it by - <host>/session/<id> for a
 * session-level server, <host>/pid/<pid>, <host>/ns/<namespace> - in a
 * directory of its user's own beneath the system tmpdir, pmix-user.<uid>,
 * whatever its session tmpdir is: so only that user can put a file at
 * those names, and a tool has one place to look. Each directory says one
 * thing once, so no name repeats what the path above it says (see
 * PMIX_PTL_RNDZ_SESSION_DIR in base.h). A root
 * system server, scheduler or system controller writes its file in
 * /run/pmix (/var/run/pmix where there is no /run), which only root can
 * write; a non-root one in its own pmix-user directory. A host that names
 * the system tmpdir gets the system files there instead, as it always did.
 * Where the pmix-user directory is not the user's - another user made it
 * first - the files go in $XDG_RUNTIME_DIR/pmix instead, when that is a
 * directory of the user's that nobody else can write.
 *
 * A reader looks in its own user's directory and its $XDG_RUNTIME_DIR/pmix,
 * root's, and those of the
 * users ptl_base_server_access names - the users whose servers it may talk
 * to - and, for the system roles, the system directory first. The walk of the
 * whole system tmpdir that finds a server of an earlier release is made
 * only with legacy servers on (ptl_base_legacy_servers).
 */

#include "src/include/pmix_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_getid.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_show_help.h"

char *pmix_ptl_base_user_dir(uid_t uid)
{
    char *path = NULL;

    if (NULL == pmix_ptl_base.system_tmpdir ||
        0 > pmix_asprintf(&path, "%s/%s%lu", pmix_ptl_base.system_tmpdir,
                          PMIX_PTL_USER_DIR_PREFIX, (unsigned long) uid)) {
        return NULL;
    }
    return path;
}

bool pmix_ptl_base_rndz_name_ok(const char *name)
{
    return NULL != name && '\0' != name[0] && '.' != name[0] &&
           NULL == strchr(name, PMIX_PATH_SEP[0]);
}

char *pmix_ptl_base_rndz_kind_path(const char *dir, const char *kind)
{
    char *path = NULL;

    if (NULL == dir || !pmix_ptl_base_rndz_name_ok(pmix_globals.hostname) ||
        0 > pmix_asprintf(&path, "%s/%s/%s", dir, pmix_globals.hostname, kind)) {
        return NULL;
    }
    return path;
}

char *pmix_ptl_base_runtime_dir(void)
{
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    char *path = NULL;

    if (NULL == xdg || '/' != xdg[0] || 0 > pmix_asprintf(&path, "%s/pmix", xdg)) {
        return NULL;
    }
    return path;
}

/* The directory a server of ours may write in: `name` under `parentfd`,
 * made with `mode` if it is not there. One that is there is used only if
 * it is a directory - not a link to one - that `owner` owns and that
 * nobody else can write; it is then given `mode`. Returns a descriptor on
 * it, or -1 with *found saying what was there instead */
static int own_dir(int parentfd, const char *name, uid_t owner, mode_t mode, struct stat *found)
{
    int fd;

    memset(found, 0, sizeof(*found));
    if (0 != mkdirat(parentfd, name, mode) && EEXIST != errno) {
        return -1;
    }
    fd = openat(parentfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (0 > fd) {
        /* a link, or something else, at the name */
        (void) fstatat(parentfd, name, found, AT_SYMLINK_NOFOLLOW);
        return -1;
    }
    if (0 != fstat(fd, found) || !S_ISDIR(found->st_mode) || owner != found->st_uid ||
        0 != (found->st_mode & (S_IWGRP | S_IWOTH))) {
        close(fd);
        return -1;
    }
    /* ours - so the mode is ours to set, whatever the umask made it */
    if ((found->st_mode & 07777) != mode) {
        (void) fchmod(fd, mode);
    }
    return fd;
}

/* what was found where our directory should be */
static void describe(const struct stat *found, char *detail, size_t len)
{
    if (0 == found->st_mode) {
        snprintf(detail, len, "it could not be made or opened: %s", strerror(errno));
    } else if (S_ISLNK(found->st_mode)) {
        snprintf(detail, len, "it is a link, owned by uid %lu", (unsigned long) found->st_uid);
    } else {
        snprintf(detail, len, "it is %s owned by uid %lu, mode %04o",
                 S_ISDIR(found->st_mode) ? "a directory" : "not a directory",
                 (unsigned long) found->st_uid, (unsigned) (found->st_mode & 07777));
    }
}

/* said once, whichever is said */
static bool said = false;

/* say that a directory we write rendezvous files in is not ours */
static void not_ours(const char *path, const struct stat *found, const char *what)
{
    char detail[128];

    if (said) {
        return;
    }
    said = true;
    describe(found, detail, sizeof(detail));
    pmix_show_help("help-ptl-base.txt", "rndz-dir-not-ours", true, path, detail, what);
}

/* $XDG_RUNTIME_DIR/pmix, made if it is not there: where XDG_RUNTIME_DIR
 * names a directory of our euid that nobody else can write */
static int open_runtime_dir(char **path)
{
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    struct stat st, found;
    int pfd, fd;

    *path = NULL;
    if (NULL == xdg || '/' != xdg[0]) {
        return -1;
    }
    pfd = open(xdg, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (0 > pfd) {
        return -1;
    }
    if (0 != fstat(pfd, &st) || geteuid() != st.st_uid ||
        0 != (st.st_mode & (S_IWGRP | S_IWOTH))) {
        close(pfd);
        return -1;
    }
    fd = own_dir(pfd, "pmix", geteuid(), S_IRWXU, &found);
    close(pfd);
    if (0 <= fd && NULL == (*path = pmix_ptl_base_runtime_dir())) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* our pmix-user directory at *path is not ours: the runtime directory in
 * its place, said once - or -1, and that said once */
static int instead(char **path, const struct stat *found)
{
    char detail[128], *rpath;
    int fd, err = errno;

    fd = open_runtime_dir(&rpath);
    /* what went wrong with our pmix-user directory, not with this one */
    errno = err;
    if (0 > fd) {
        not_ours(*path, found, "tools of this user cannot find this server by its files");
        return -1;
    }
    if (!said) {
        said = true;
        describe(found, detail, sizeof(detail));
        pmix_show_help("help-ptl-base.txt", "rndz-dir-elsewhere", true, *path, detail, rpath);
    }
    free(*path);
    *path = rpath;
    return fd;
}

/* the mode of the directories tools find our files in: a tool of another
 * user we take must be able to open our files at their names - not list
 * them */
static mode_t user_dir_mode(void)
{
    mode_t mode = S_IRWXU;

    if (pmix_ptl_base.allow_foreign_tools) {
        mode |= S_IXGRP | S_IXOTH;
    }
    return mode;
}

int pmix_ptl_base_open_kind_dir(int dirfd, const char *dir, const char *kind, char **path)
{
    struct stat found;
    mode_t mode = user_dir_mode();
    int hfd, kfd, lfd;
    char *where = NULL;

    *path = pmix_ptl_base_rndz_kind_path(dir, kind);
    if (NULL == *path) {
        pmix_output_verbose(2, pmix_ptl_base_framework.framework_output,
                            "ptl:base: host name %s cannot name a directory - no %s files",
                            pmix_globals.hostname, kind);
        return -1;
    }
    /* each held to the rule the pmix-user directory is: one nobody else
     * could have put there, though nobody else can write the directory it
     * is in */
    hfd = own_dir(dirfd, pmix_globals.hostname, geteuid(), mode, &found);
    if (0 > hfd) {
        (void) pmix_asprintf(&where, "%s/%s", dir, pmix_globals.hostname);
        goto bad;
    }
    kfd = own_dir(hfd, kind, geteuid(), mode, &found);
    close(hfd);
    if (0 > kfd) {
        goto bad;
    }
    /* the locks are ours alone to open */
    lfd = own_dir(kfd, PMIX_PTL_LOCK_DIR, geteuid(), S_IRWXU, &found);
    if (0 > lfd) {
        close(kfd);
        (void) pmix_asprintf(&where, "%s/%s", *path, PMIX_PTL_LOCK_DIR);
        goto bad;
    }
    close(lfd);
    return kfd;

bad:
    /* the directory that failed: the host's, the kind's, or its locks' */
    not_ours((NULL == where) ? *path : where, &found,
             "tools cannot find this server by the files that go there");
    free(where);
    free(*path);
    *path = NULL;
    return -1;
}

int pmix_ptl_base_open_user_dir(char **path)
{
    struct stat found;
    char name[64];
    mode_t mode;
    int pfd, fd;

    *path = pmix_ptl_base_user_dir(geteuid());
    if (NULL == *path) {
        return -1;
    }
    mode = user_dir_mode();
    snprintf(name, sizeof(name), "%s%lu", PMIX_PTL_USER_DIR_PREFIX, (unsigned long) geteuid());
    memset(&found, 0, sizeof(found));
    pfd = pmix_os_dirpath_open_dir(pmix_ptl_base.system_tmpdir);
    if (0 > pfd) {
        return instead(path, &found);
    }
    fd = own_dir(pfd, name, geteuid(), mode, &found);
    close(pfd);
    if (0 > fd) {
        return instead(path, &found);
    }
    return fd;
}

/* /run/pmix, else /var/run/pmix: where /run, or /var/run, is a directory
 * only root can write */
static int open_run_dir(char **path)
{
    const char *runs[] = {"/run", "/var/run", NULL};
    struct stat st, found;
    int n, pfd, fd;

    for (n = 0; NULL != runs[n]; n++) {
        pfd = open(runs[n], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (0 > pfd) {
            continue;
        }
        if (0 != fstat(pfd, &st) || 0 != st.st_uid || 0 != (st.st_mode & (S_IWGRP | S_IWOTH))) {
            close(pfd);
            continue;
        }
        fd = own_dir(pfd, "pmix", 0, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH, &found);
        close(pfd);
        if (0 <= fd) {
            if (0 > pmix_asprintf(path, "%s/pmix", runs[n])) {
                close(fd);
                return -1;
            }
            return fd;
        }
    }
    return -1;
}

int pmix_ptl_base_open_system_dir(char **path)
{
    int fd;

    *path = NULL;
    /* a system tmpdir the host named is the host's choice, as before */
    if (pmix_ptl_base.system_tmpdir_given) {
        fd = pmix_os_dirpath_open_dir(pmix_ptl_base.system_tmpdir);
        if (0 <= fd && NULL == (*path = strdup(pmix_ptl_base.system_tmpdir))) {
            close(fd);
            fd = -1;
        }
        return fd;
    }
    if (0 == geteuid()) {
        fd = open_run_dir(path);
        if (0 <= fd) {
            return fd;
        }
    }
    /* a non-root one - or root where /run cannot be used - in its own */
    return pmix_ptl_base_open_user_dir(path);
}

/* append a directory, once */
static void add_dir(char ***dirs, char *dir)
{
    int n;

    if (NULL == dir) {
        return;
    }
    for (n = 0; NULL != *dirs && NULL != (*dirs)[n]; n++) {
        if (0 == strcmp((*dirs)[n], dir)) {
            free(dir);
            return;
        }
    }
    PMIx_Argv_append_nosize(dirs, dir);
    free(dir);
}

char **pmix_ptl_base_rndz_dirs(bool system_role)
{
    char **dirs = NULL;
    size_t n;

    if (system_role) {
        /* a system tmpdir that was named, first - and /run/pmix whether or
         * not one was: a process a server started is handed the server's
         * system tmpdir in its environment, named or not, so it cannot
         * tell which the server had, and only root can write there */
        if (pmix_ptl_base.system_tmpdir_given) {
            add_dir(&dirs, strdup(pmix_ptl_base.system_tmpdir));
        }
        /* where root's system server writes - /run/pmix, else its own
         * pmix-user directory - only for root, or a connect told to take a
         * server of root's; then our own user's, and its runtime
         * directory, for a system server our user runs */
        if (0 == geteuid() || pmix_ptl_base_root_requested()) {
            add_dir(&dirs, strdup("/run/pmix"));
            add_dir(&dirs, strdup("/var/run/pmix"));
            add_dir(&dirs, pmix_ptl_base_user_dir(0));
        }
        add_dir(&dirs, pmix_ptl_base_user_dir(geteuid()));
        add_dir(&dirs, pmix_ptl_base_runtime_dir());
    } else {
        add_dir(&dirs, pmix_ptl_base_user_dir(geteuid()));
        add_dir(&dirs, pmix_ptl_base_runtime_dir());
        /* root's files are looked for only by a connect told to take a
         * server running as root */
        if (pmix_ptl_base_root_requested()) {
            add_dir(&dirs, pmix_ptl_base_user_dir(0));
        }
    }
    /* the directories of the other users whose servers this connect
     * takes: those PMIX_SERVER_UID names, where it was given - else those
     * ptl_base_server_access names */
    if (pmix_ptl_base.server_uids.given) {
        for (n = 0; n < pmix_ptl_base.server_uids.nuids; n++) {
            add_dir(&dirs, pmix_ptl_base_user_dir(pmix_ptl_base.server_uids.uids[n]));
        }
    } else {
        for (n = 0; n < pmix_ptl_base.naccess_uids; n++) {
            add_dir(&dirs, pmix_ptl_base_user_dir(pmix_ptl_base.access_uids[n]));
        }
    }
    return dirs;
}

/* Whether to look for servers of earlier releases where they write their
 * files: a client's or tool's question, asked by ptl_base_legacy_servers
 * (or ptl_base_legacy_peers), and only in a PMIx that can connect to such
 * a server. Whether a server takes clients of earlier releases has no
 * bearing on it */
bool pmix_ptl_base_legacy_walk(void)
{
#if PMIX_ENABLE_LEGACY_SERVERS
    return pmix_ptl_base.legacy_servers_param || pmix_ptl_base.legacy_peers_param;
#else
    return false;
#endif
}

bool pmix_ptl_base_system_owner_ok(const pmix_connection_t *cn)
{
    /* asking for a system server is no reason to take root's: only being
     * told to is */
    return cn->owner_known && pmix_ptl_base_uid_taken(cn->owner);
}

bool pmix_ptl_base_search_uid_ok(uid_t owner, bool local)
{
    if (pmix_ptl_base.server_expect_given) {
        return pmix_ptl_base_expected_id("/proc/self/uid_map", (uint32_t) owner,
                                         (uint32_t) pmix_ptl_base.server_expect_uid,
                                         pmix_ptl_base.server_expect_userns);
    }
    /* root's only where the connect asked for a server running as root */
    if (pmix_ptl_base_uid_taken(owner)) {
        return true;
    }
    /* a group names users a file's owner does not say - but users named
     * by PMIX_SERVER_UID are all there are */
    return local && !pmix_ptl_base.server_uids.given && 0 < pmix_ptl_base.naccess_gids;
}

bool pmix_ptl_base_search_owner_ok(const pmix_connection_t *cn)
{
    if (!cn->owner_known) {
        return true;
    }
    return pmix_ptl_base_search_uid_ok(cn->owner, NULL != cn->local_uri);
}

bool pmix_ptl_base_search_dir_ok(uid_t owner, const char *uidmap)
{
    uint32_t out;

    return 0 == owner || geteuid() == owner || pmix_ptl_base_search_uid_ok(owner, true) ||
           PMIX_ERR_NOT_FOUND == pmix_util_id_to_parent(uidmap, (uint32_t) owner, &out);
}
