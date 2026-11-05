/* -*- C -*-
 *
 * Copyright (c) 2004-2007 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2012      Los Alamos National Security, Inc.  All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015-2020 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2024 Nanook Consulting  All rights reserved.
 * Copyright (c) 2023      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 */
#ifndef PMIX_PTL_BASE_H_
#define PMIX_PTL_BASE_H_

#include "src/include/pmix_config.h"

#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h> /* for struct timeval */
#endif
#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h> /* for struct stat */
#endif

#include "src/class/pmix_pointer_array.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"

#include "src/include/pmix_globals.h"
#include "src/include/pmix_stdatomic.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"
#include "src/mca/ptl/ptl.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PMIX_EXPORT extern pmix_mca_base_framework_t pmix_ptl_base_framework;
/**
 * PTL select function
 *
 * Cycle across available components and construct the list
 * of active modules
 */
PMIX_EXPORT pmix_status_t pmix_ptl_base_select(void);

/* A directory this process made, held so that finalize removes it from
 * wherever it has come to be: a descriptor on the directory holding it,
 * its name there, one on the directory itself, and what that is. parentfd
 * is -1 when there is nothing to remove - we did not make it, or could
 * not hold it */
typedef struct {
    bool created;
    int parentfd;
    int fd;
    char *name;
    char *path;        // where it was made, for messages
    struct stat st;
} pmix_ptl_made_dir_t;
#define PMIX_PTL_MADE_DIR_STATIC_INIT {.created = false, .parentfd = -1, .fd = -1, .name = NULL, .path = NULL}

/* framework globals */
struct pmix_ptl_base_t {
    bool initialized;
    bool selected;
    pmix_list_t posted_recvs; // list of pmix_ptl_posted_recv_t
    pmix_list_t unexpected_msgs;
    pmix_listener_t listener;
    /* connections accepted but whose connect-ack has not started to
     * arrive, in accept order - see connection_event_handler */
    pmix_list_t pending_connections;
    struct sockaddr_storage *connection;
    uint32_t current_tag;
    size_t max_msg_size;
    char *session_tmpdir;
    char *system_tmpdir;
    /* ptl_base_tmpdir_check: "warn", "refuse" or "silent" - see ptl_base_tmpdir.c */
    char *tmpdir_check;
    char *report_uri;
    char *uri;
    char *urifile;
    char *sysctrlr_filename;
    char *scheduler_filename;
    char *system_filename;
    char *session_filename;
    char *nspace_filename;
    char *pid_filename;
    char *rendezvous_filename;
    /* the directories we made for the rendezvous file, and in place of
     * the session and system tmpdirs, if we made them */
    pmix_ptl_made_dir_t rendezvous_dir;
    pmix_ptl_made_dir_t session_dir;
    pmix_ptl_made_dir_t system_dir;
    bool created_rendezvous_file;
    bool created_sysctrlr_filename;
    bool created_scheduler_filename;
    bool created_system_filename;
    bool created_session_filename;
    bool created_nspace_filename;
    bool created_pid_filename;
    bool created_urifile;
    /* a descriptor on the directory holding each rendezvous file we
     * created, so the file is removed from the directory it was created
     * in rather than wherever its name leads by then. -1 when none */
    int rendezvous_dirfd;
    int sysctrlr_dirfd;
    int scheduler_dirfd;
    int system_dirfd;
    int session_dirfd;
    int nspace_dirfd;
    int pid_dirfd;
    /* the same for the report file, the file it was when we wrote it, and
     * a descriptor on that file, which keeps its identity from passing to
     * another */
    int urifile_dirfd;
    int urifile_fd;
    struct stat urifile_st;
    bool remote_connections;
    bool connections_specified;
    bool system_tool;
    bool allow_foreign_tools;
    bool session_tool;
    bool tool_support;
    char *if_include;
    char *if_exclude;
    int ipv4_port;
    bool disable_ipv4_family;
    int ipv6_port;
    bool disable_ipv6_family;
    int max_retries;
    int wait_to_connect;
    int handshake_wait_time;
    int connect_wait; // this connect's bound in seconds, from PMIX_TIMEOUT - 0 if none
    int handshake_max_retries;
    /* how many directories below the system tmpdir a search for a
     * server's rendezvous file descends - see pmix_ptl_base_df_search */
    int search_depth;
    /* seconds a server waits for the rest of an incoming connect-ack once
     * it has started to arrive - see pmix_ptl_base_connection_handler */
    int connect_ack_timeout;
    /* the most connections that may be waiting to start their connect-ack,
     * as the max_pending_connections parameter gives it, and as
     * pmix_ptl_base_start_listening works it out from that - 0 there means
     * no limit. See connection_event_handler */
    int max_pending_connections;
    int pending_cap;
    /* how a server uses the kernel's record of who owns a connecting
     * peer's end of the connection - one of PMIX_PTL_OWNER_CHECK_* */
    int peer_owner_check;
};

/* values of ptl_base_peer_owner_check */
#define PMIX_PTL_OWNER_CHECK_OFF      0  // do not ask the kernel
#define PMIX_PTL_OWNER_CHECK_MISMATCH 1  // refuse a peer the kernel names as someone else
#define PMIX_PTL_OWNER_CHECK_REQUIRE  2  // ... and one the kernel cannot vouch for
typedef struct pmix_ptl_base_t pmix_ptl_base_t;

PMIX_EXPORT extern pmix_ptl_base_t pmix_ptl_base;

typedef struct {
    pmix_list_item_t super;
    int sd;
    char *nspace;
    pmix_rank_t rank;
    char *uri;
    char *version;
} pmix_connection_t;
PMIX_CLASS_DECLARATION(pmix_connection_t);

/* API stubs */
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_notification_cbfunc(pmix_ptl_cbfunc_t cbfunc);
PMIX_EXPORT pmix_status_t pmix_ptl_base_connect_to_peer(struct pmix_peer_t *peer,
                                                        pmix_info_t info[], size_t ninfo,
                                                        char **suri);
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_uri_file(char *filename,
                                                       bool optional,
                                                       pmix_list_t *connections);
/* As pmix_ptl_base_parse_uri_file, for a file at one of the fixed
 * rendezvous names (pmix.sys.<host>, pmix.sched.<host>,
 * pmix.sysctrlr.<host>): the file is used only if it is a regular file */
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_rndz_file(char *filename,
                                                        bool optional,
                                                        pmix_list_t *connections);

PMIX_EXPORT pmix_status_t pmix_ptl_base_setup_connection(char *uri,
                                                         struct sockaddr_storage *connection,
                                                         size_t *len);

PMIX_EXPORT pmix_status_t pmix_ptl_base_create_listener(pmix_info_t info[], size_t ninfo);
PMIX_EXPORT void pmix_ptl_base_start_listening(void);
PMIX_EXPORT void pmix_ptl_base_stop_listening(void);
/* What the listener does when accept() on lt fails with err: nothing for an
 * error that concerns only the connection, a pause and a retry a second
 * later for anything else, and a stop once the retries of an error that
 * does not clear on its own run out. Runs on the progress thread */
PMIX_EXPORT void pmix_ptl_base_accept_failed(pmix_listener_t *lt, int err);

/* base support functions */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_server_uris(pmix_peer_t *peer, char **evar);
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_directives(pmix_info_t *info, size_t ninfo);
PMIX_EXPORT pmix_status_t pmix_ptl_base_setup_fork(const pmix_proc_t *proc, char ***env);
PMIX_EXPORT void pmix_ptl_base_send_handler(int sd, short flags, void *cbdata);
PMIX_EXPORT void pmix_ptl_base_recv_handler(int sd, short flags, void *cbdata);
PMIX_EXPORT void pmix_ptl_base_process_msg(int fd, short flags, void *cbdata);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_nonblocking(int sd);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_blocking(int sd);
PMIX_EXPORT pmix_status_t pmix_ptl_base_send_blocking(int sd, char *ptr, size_t size);
PMIX_EXPORT pmix_status_t pmix_ptl_base_recv_blocking(int sd, char *data, size_t size);
PMIX_EXPORT pmix_status_t pmix_ptl_base_connect(struct sockaddr_storage *addr, pmix_socklen_t len,
                                                int *fd);
PMIX_EXPORT void pmix_ptl_base_connection_handler(int sd, short args, void *cbdata);
PMIX_EXPORT pmix_status_t pmix_ptl_base_setup_listener(pmix_info_t info[], size_t ninfo);
PMIX_EXPORT pmix_status_t pmix_ptl_base_send_connect_ack(int sd);
PMIX_EXPORT pmix_status_t pmix_ptl_base_recv_connect_ack(int sd);
PMIX_EXPORT void pmix_ptl_base_lost_connection(pmix_peer_t *peer, pmix_status_t err);
PMIX_EXPORT bool pmix_ptl_base_peer_is_earlier(pmix_peer_t *peer, uint8_t major, uint8_t minor,
                                               uint8_t release);
PMIX_EXPORT void pmix_ptl_base_query_servers(int sd, short args, void *cbdata);
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_uri(const char *evar, char **nspace,
                                                  pmix_rank_t *rank, char **suri);
/* Search dirname and the directories below it for rendezvous files. With
 * exact, a file's name must be the whole of prefix; otherwise it need
 * only begin with it. */
/* The pid a rendezvous file records for its writer (its third line), in
 * *pid. False for a line that is not one - garbled, or wider than this
 * system's pid_t: narrowed, 4294967295 would become -1, which asks kill()
 * about every process we may signal */
PMIX_EXPORT bool pmix_ptl_base_rndz_pid(const char *line, pid_t *pid);

/* Whether the process a rendezvous file names has gone: it is not running,
 * or it is us - and we did not write the file, so it is a leftover from an
 * earlier process that was given our pid. A process of another user is
 * running (kill() answers EPERM) */
PMIX_EXPORT bool pmix_ptl_base_pid_gone(pid_t pid);

PMIX_EXPORT pmix_status_t pmix_ptl_base_df_search(char *dirname, char *prefix, bool exact,
                                                  pmix_info_t info[], size_t ninfo, bool optional,
                                                  pmix_list_t *connections);
PMIX_EXPORT pmix_rnd_flag_t pmix_ptl_base_set_flag(size_t *sz);
PMIX_EXPORT pmix_status_t pmix_ptl_base_make_connection(pmix_peer_t *peer, char *suri,
                                                        pmix_info_t *iptr, size_t niptr);
PMIX_EXPORT pmix_status_t pmix_ptl_base_complete_connection(pmix_peer_t *peer, char *nspace,
                                                            pmix_rank_t rank);
/* Whether a failed connect() is one a moment's wait may cure - the
 * listener's backlog is full, or the call was interrupted - and the delay
 * before attempt `tries` (counted from 1) after one: 10 ms, doubling, at
 * most 1 s. Any other failure is tried again at once, as a server that is
 * not there is not going to be there in 10 ms either */
#define PMIX_PTL_CONNECT_BUSY(e) \
    (EAGAIN == (e) || EWOULDBLOCK == (e) || ENOBUFS == (e) || EINTR == (e))
PMIX_EXPORT void pmix_ptl_base_connect_backoff(int tries, struct timeval *tv);

/* The bound, in seconds, on the connect being made: the caller's
 * PMIX_TIMEOUT, else ptl_base_handshake_wait_time. 0 is no bound */
PMIX_EXPORT int pmix_ptl_base_connect_wait(void);

PMIX_EXPORT pmix_status_t pmix_ptl_base_set_timeout(pmix_peer_t *peer, struct timeval *save,
                                                    pmix_socklen_t *sz, bool *sockopt);
PMIX_EXPORT void pmix_ptl_base_setup_socket(pmix_peer_t *peer);
PMIX_EXPORT pmix_status_t pmix_ptl_base_client_handshake(pmix_peer_t *peer, pmix_status_t reply);
PMIX_EXPORT pmix_status_t pmix_ptl_base_tool_handshake(pmix_peer_t *peer, pmix_status_t rp);
PMIX_EXPORT char **pmix_ptl_base_split_and_resolve(const char *orig_str,
                                                   const char *name);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_peer(pmix_peer_t *peer, char *evar);
PMIX_EXPORT char *pmix_ptl_base_get_cmd_line(void);

/* What pmix_ptl_base_judge_dir makes of a directory on a tmpdir's path */
typedef enum {
    PMIX_PTL_DIR_OK,
    PMIX_PTL_DIR_OWNER,    // a directory above the tmpdir, owned by someone else
    PMIX_PTL_DIR_WRITABLE  // others may write it, and it is not sticky
} pmix_ptl_dir_verdict_t;

/* Judge one directory on the path of a server's tmpdir - see
 * ptl_base_tmpdir.c. `last` says it is the tmpdir itself; `owner_unmapped`
 * that its owner is an id from outside our user namespace; `upg` that its
 * group's only member is its owner */
PMIX_EXPORT pmix_ptl_dir_verdict_t pmix_ptl_base_judge_dir(uid_t owner, mode_t mode, bool last,
                                                           uid_t euid, bool owner_unmapped,
                                                           bool upg);

/* Whether `group` is `owner`'s private group: every member it lists is the
 * owner, who is in it */
PMIX_EXPORT bool pmix_ptl_base_private_group(uid_t owner, gid_t group);

/* Walk the server's session and system tmpdirs from "/", before anything
 * is made in them, and report each directory another user could change.
 * PMIX_ERR_SILENT then if ptl_base_tmpdir_check=refuse; the server runs
 * on with "warn", the default; with "silent", nothing is checked */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_tmpdirs(void);

END_C_DECLS

#endif
