/*
 * Copyright (c) 2016-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#ifndef PMIX_GETID_H
#define PMIX_GETID_H

#include "src/include/pmix_config.h"
#include "pmix_common.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif

BEGIN_C_DECLS

/* Ask the kernel for the credentials of the process on the far end of
 * the connected socket `sd`, and write them to *uid and *gid.
 *
 * Returns PMIX_SUCCESS, in which case both out-parameters have been
 * written; PMIX_ERR_INVALID_CRED if the descriptor has no credentials
 * to report, in which case neither has; or PMIX_ERR_NOT_SUPPORTED on a
 * platform that offers no way to ask. Only a connected AF_UNIX socket
 * gives a meaningful answer - see src/util/AGENTS.md. */
PMIX_EXPORT pmix_status_t pmix_util_getid(int sd, uid_t *uid, gid_t *gid);

/* Ask the kernel for the pid of the process on the far end of the
 * connected socket `sd`, as this process's pid namespace numbers it, and
 * write it to *pid.
 *
 * Returns PMIX_SUCCESS, in which case *pid has been written;
 * PMIX_ERR_NOT_FOUND if the descriptor has no pid to report - a TCP
 * socket has none; or PMIX_ERR_NOT_SUPPORTED on a platform that offers
 * no way to ask. *pid is written only on PMIX_SUCCESS. */
PMIX_EXPORT pmix_status_t pmix_util_getpid(int sd, pid_t *pid);

/* Ask the kernel for the groups of the process on the far end of the
 * connected socket `sd`, as they were when it connected, and return them
 * in *gids (malloc'd, the caller frees it) and *ngids. Linux reports the
 * supplementary groups; macOS and FreeBSD report at most 16 groups, the
 * effective gid first. Either way the effective gid may not be among
 * them, and the list may be empty.
 *
 * Returns PMIX_SUCCESS, in which case both out-parameters have been
 * written; PMIX_ERR_NOT_FOUND if the descriptor has no groups to report;
 * PMIX_ERR_NOMEM; or PMIX_ERR_NOT_SUPPORTED on a platform that offers no
 * way to ask. *gids is NULL on anything but PMIX_SUCCESS. Only a connected
 * AF_UNIX socket gives an answer. */
PMIX_EXPORT pmix_status_t pmix_util_getgroups(int sd, gid_t **gids, size_t *ngids);

/* For the unit tests alone, and nothing outside a test's own code sets
 * it: pmix_util_getgroups() answers as on a platform with no way to ask */
PMIX_EXPORT extern bool pmix_util_getgroups_test_unavailable;

/* Ask the kernel which user owns the far end of the connected TCP
 * socket `sd`, and write it to *uid. This works only when that far end
 * is a socket on this host: the answer comes from the kernel's own table
 * of TCP connections, looked up by the connection's addresses and ports,
 * so it is the uid that created the peer's socket - not anything the
 * peer said. The kernel does not record a group, so none is returned.
 * When the peer reaches us through a relay on this host - a process
 * that accepts its connection and opens one of its own to us - the far
 * end is the relay's socket, and the uid is the relay's.
 *
 * macOS shows a process that is not root only its own connections in
 * that table. There the peer's socket is found instead among the
 * descriptors of the processes this one may describe - its own user's,
 * or every one as root - and the uid is the one its holder runs as.
 *
 * Returns:
 *   PMIX_SUCCESS            *uid holds the owner
 *   PMIX_ERR_NOT_FOUND      no established connection with that address
 *                           pair exists in this host's table - the peer is
 *                           on another host or in another network
 *                           namespace, or has already gone away. On macOS
 *                           also: no process this one may describe holds
 *                           it, or processes of more than one user do
 *   PMIX_ERR_NOT_SUPPORTED  this platform offers no way to ask
 *   PMIX_ERR_OUT_OF_RESOURCE  it does, but this process could not ask it
 *                           now - it is out of descriptors or memory, or
 *                           the table kept growing past the buffer. No
 *                           answer, and not to be taken for the one above
 *   PMIX_ERR_RESOURCE_BUSY  (macOS) the search for the holder looked at
 *                           pmix_util_tcp_search_max_fds descriptors
 *                           without an answer
 *   PMIX_ERR_BAD_PARAM      `sd` is not a connected IPv4/IPv6 socket
 *
 * *uid is written only on PMIX_SUCCESS. */
PMIX_EXPORT pmix_status_t pmix_util_getid_tcp(int sd, uid_t *uid);

/* The most descriptors one search for the process holding a TCP
 * connection looks at - pmix_util_getpid_tcp(), pmix_util_pid_holds_tcp(),
 * and pmix_util_getid_tcp() on macOS - before it gives up with
 * PMIX_ERR_RESOURCE_BUSY; 0, the default, for no limit. A server taking
 * legacy clients sets it from ptl_base_legacy_search_max_fds while its
 * search thread runs, and nothing else sets it: a client or tool checking
 * its server over TCP is not limited */
PMIX_EXPORT extern size_t pmix_util_tcp_search_max_fds;

/* For the unit tests alone, and nothing outside a test's own code sets
 * it: pmix_util_getid_tcp() answers as on a platform with no table of TCP
 * connections */
PMIX_EXPORT extern bool pmix_util_getid_test_no_tcp_table;

/* For the unit tests alone, as above: while this is above zero,
 * pmix_util_getid_tcp() takes one from it and answers PMIX_ERR_NOT_FOUND,
 * as for a connection the table does not list yet */
PMIX_EXPORT extern int pmix_util_getid_test_unlisted;

/* For the unit tests alone, as above: when this is not (uid_t) -1,
 * pmix_util_getid_tcp() answers it as the owner of a connection the
 * table lists, so one test process can stand in for peers of several
 * users. pmix_util_getpid_tcp() still looks for the connection among the
 * processes of the owner the table names */
PMIX_EXPORT extern uid_t pmix_util_getid_test_owner;

/* When process `pid` started, as an opaque value in *start: two
 * processes that ever had the same pid have different ones, and a process
 * keeps its own across an exec. On Linux it comes from /proc/<pid>/stat,
 * on macOS and FreeBSD from the KERN_PROC_PID sysctl.
 *
 * Returns:
 *   PMIX_SUCCESS            *start holds it
 *   PMIX_ERR_NOT_FOUND      there is no process `pid` that this process
 *                           can see - a /proc mounted hidepid=2, or a
 *                           FreeBSD that hides other users' processes,
 *                           answers so for one it hides; a FreeBSD
 *                           process swapped out has no start time either
 *   PMIX_ERR_NO_PERMISSIONS this process may not ask about it
 *   PMIX_ERR_OUT_OF_RESOURCE  this process is out of descriptors or memory
 *   PMIX_ERR_NOT_SUPPORTED  this platform offers no way to ask
 *   PMIX_ERR_BAD_PARAM      `pid` is not above 0
 *
 * *start is written only on PMIX_SUCCESS. */
PMIX_EXPORT pmix_status_t pmix_util_proc_start(pid_t pid, uint64_t *start);

/* For the unit tests alone, and nothing outside a test's own code sets
 * it: added to every start time pmix_util_proc_start() returns, so a test
 * can make a process look as if it were another that had the same pid */
PMIX_EXPORT extern uint64_t pmix_util_proc_start_test_shift;

/* 1 where pmix_util_getpid_tcp() and pmix_util_proc_getenv() can answer
 * - Linux and macOS - and 0 where they answer PMIX_ERR_NOT_SUPPORTED. Set
 * whether or not legacy clients are built, which alone compiles them, so
 * a test may ask it either way */
#if defined(__linux__) || defined(__APPLE__)
#    define PMIX_UTIL_HAVE_GETPID_TCP 1
#else
#    define PMIX_UTIL_HAVE_GETPID_TCP 0
#endif

#if PMIX_ENABLE_LEGACY_CLIENTS
/* Only in a build that takes clients of earlier releases, which connect
 * over TCP and present no connection token.
 *
 * Ask the kernel which process holds the far end of the connected TCP
 * socket `sd`, and write its pid to *pid. The connection's owner comes
 * from the kernel's TCP table, as for pmix_util_getid_tcp(), and the
 * process is found among that user's processes by looking through their
 * descriptors for the socket - on Linux through /proc/<pid>/fd, on macOS
 * through proc_pidfdinfo(). `claimed`, the pid the peer said it has, is
 * looked at first and taken only if it holds the socket; 0 if it named
 * none. This is slow: with a wrong or missing claim it looks at every
 * process the owner runs.
 *
 * Returns:
 *   PMIX_SUCCESS            *pid holds the process
 *   PMIX_ERR_NOT_FOUND      no single process of the owner's that this
 *                           process may look at holds it: none, or more
 *                           than one and none of them `claimed` - or the
 *                           connection is not in the table
 *   PMIX_ERR_NO_PERMISSIONS (Linux) none was found, and some of the
 *                           owner's processes could not be looked at -
 *                           this process runs as another user and not
 *                           root, or the process is not dumpable. On macOS
 *                           such a connection has no owner this process
 *                           can name, and is PMIX_ERR_NOT_FOUND
 *   PMIX_ERR_NOT_SUPPORTED  this platform offers no way to ask
 *   PMIX_ERR_OUT_OF_RESOURCE, PMIX_ERR_NOMEM  it could not ask now
 *   PMIX_ERR_RESOURCE_BUSY  it looked at pmix_util_tcp_search_max_fds
 *                           descriptors without an answer
 *   PMIX_ERR_BAD_PARAM      `sd` is not a connected IPv4/IPv6 socket
 *
 * *pid is written only on PMIX_SUCCESS. */
PMIX_EXPORT pmix_status_t pmix_util_getpid_tcp(int sd, pid_t claimed, pid_t *pid);

/* For the unit tests alone, and nothing outside a test's own code sets
 * it: pmix_util_getpid_tcp() answers PMIX_ERR_NO_PERMISSIONS for every
 * connection, as for a peer of a user whose processes a server not run as
 * root may not look at */
PMIX_EXPORT extern bool pmix_util_getpid_test_denied;

/* Whether process `pid` holds the far end of the connected TCP socket
 * `sd` now - a check, after the fact, of a pid pmix_util_getpid_tcp()
 * gave, in case that process has gone and its pid been reused. Returns
 * PMIX_SUCCESS, PMIX_ERR_NOT_FOUND, PMIX_ERR_NO_PERMISSIONS,
 * PMIX_ERR_NOT_SUPPORTED, PMIX_ERR_OUT_OF_RESOURCE, PMIX_ERR_RESOURCE_BUSY
 * (more than pmix_util_tcp_search_max_fds descriptors) or
 * PMIX_ERR_BAD_PARAM */
PMIX_EXPORT pmix_status_t pmix_util_pid_holds_tcp(int sd, pid_t pid);

/* The value `name` had in the environment process `pid` was started
 * with - /proc/<pid>/environ on Linux, KERN_PROCARGS2 on macOS - in a
 * string the caller frees, after zeroing it if it is a secret. Only a
 * process of this user, or any process if this one runs as root, can be
 * read. A process can rewrite that block in its own memory, but not
 * enlarge it.
 *
 * Returns PMIX_SUCCESS, PMIX_ERR_NOT_FOUND (no such variable, or no such
 * process), PMIX_ERR_NO_PERMISSIONS, PMIX_ERR_NOT_SUPPORTED, PMIX_ERR_NOMEM
 * or PMIX_ERR_BAD_PARAM. *value is NULL unless PMIX_SUCCESS. */
PMIX_EXPORT pmix_status_t pmix_util_proc_getenv(pid_t pid, const char *name, char **value);

/* For the unit tests alone, and nothing outside a test's own code sets
 * it: pmix_util_proc_getenv() answers for this process from its current
 * environment, so a test that connects to its own server as a peer of an
 * earlier release can put the token there */
PMIX_EXPORT extern bool pmix_util_proc_getenv_test_current;
#endif

/* An id the kernel reported, in this process's user namespace, as the
 * parent of that namespace numbers it - where a server outside it runs.
 * The kernel reports a peer's ids translated into the reader's namespace,
 * by the mapping in `mapfile` (/proc/self/uid_map or gid_map): lines of
 * "<first id inside> <first id outside> <count>". In the initial
 * namespace that mapping is the identity.
 *
 * Returns PMIX_SUCCESS with *out written; PMIX_ERR_NOT_FOUND if no line
 * maps `id`; PMIX_ERR_NOT_SUPPORTED where there is no such file - a
 * platform without user namespaces. */
PMIX_EXPORT pmix_status_t pmix_util_id_to_parent(const char *mapfile, uint32_t id,
                                                 uint32_t *out);

/* Whether `mapfile` (as for pmix_util_id_to_parent) maps every id to
 * itself - a single line "0 0 4294967295", as in the initial user
 * namespace - or cannot be read, as where there are no user namespaces.
 * In any other namespace some ids are not mapped, and the kernel reports
 * each of them as the overflow id */
PMIX_EXPORT bool pmix_util_id_map_is_identity(const char *mapfile);

/* The user namespace this process runs in, as the kernel names it: the
 * device and inode of /proc/self/ns/user. False where there is none to
 * read - a platform without user namespaces, or no /proc */
PMIX_EXPORT bool pmix_util_userns_id(uint64_t *dev, uint64_t *ino);

/* The uid, and the gid, the kernel reports for an id not mapped into this
 * process's user namespace: /proc/sys/kernel/overflowuid and overflowgid,
 * 65534 where those cannot be read */
PMIX_EXPORT uint32_t pmix_util_overflow_uid(void);
PMIX_EXPORT uint32_t pmix_util_overflow_gid(void);

/* Whether `id`, as the kernel reported it for a peer, is the `overflow`
 * id and `mapfile` (as for pmix_util_id_to_parent) has no line for it -
 * so that it names no id of this process's user namespace. False where
 * the map has a line for the overflow id (a subordinate-id range that
 * covers it), and where there is no map file */
PMIX_EXPORT bool pmix_util_id_from_outside(const char *mapfile, uint32_t id, uint32_t overflow);

END_C_DECLS

#endif /* PMIX_GETID_H */
