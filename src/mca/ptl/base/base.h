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
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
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

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_pointer_array.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"

#include "src/include/pmix_globals.h"
#include "src/include/pmix_stdatomic.h"
#include "src/mca/psec/psec.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"
#include "src/mca/ptl/ptl.h"
#include "src/util/pmix_fd.h"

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

/* how many times a client or tool retries a connect() that fails - both
 * the blocking and the event-driven connect make this many retries after
 * the first attempt */
#define PMIX_MAX_RETRIES 10

/* What a connect does when the connection file it was named is not there
 * yet: wait for it, as it always has; return PMIX_ERR_TEMP_UNAVAILABLE at
 * once, for a caller on the progress thread that looks again from a timer;
 * or, that caller's last look, report the file missing without waiting */
#define PMIX_PTL_FILE_WAIT      0
#define PMIX_PTL_FILE_DEFER     1
#define PMIX_PTL_FILE_LAST_LOOK 2

/* Whether a failed connect() is one a moment's wait may cure - the
 * listener's backlog is full, or the call was interrupted - and the delay
 * before attempt `tries` (counted from 1) after one: 10 ms, doubling, at
 * most 1 s. Any other failure is tried again at once, as a server that is
 * not there is not going to be there in 10 ms either */
#define PMIX_PTL_CONNECT_BUSY(e) \
    (EAGAIN == (e) || EWOULDBLOCK == (e) || ENOBUFS == (e) || EINTR == (e))
PMIX_EXPORT void pmix_ptl_base_connect_backoff(int tries, struct timeval *tv);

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

/* a transport in use, on pmix_ptl_base.actives in priority order */
typedef struct {
    pmix_list_item_t super;
    int priority;
    pmix_ptl_base_component_t *component;
    pmix_ptl_module_t *module;
} pmix_ptl_base_active_t;
PMIX_CLASS_DECLARATION(pmix_ptl_base_active_t);

/* What the server that started us said of its user namespace, against
 * ours: nothing, the same one, or another */
typedef enum {
    PMIX_PTL_USERNS_UNSTATED = 0,
    PMIX_PTL_USERNS_SAME,
    PMIX_PTL_USERNS_OTHER
} pmix_ptl_userns_t;

/* The users a connect was told its server must run as (PMIX_SERVER_UID):
 * one uid, or a comma-delimited list of them. When given, they are the
 * only users whose server the connect takes - see pmix_ptl_base_uid_taken */
typedef struct {
    bool given;
    uid_t *uids;
    size_t nuids;
} pmix_ptl_uid_list_t;
#define PMIX_PTL_UID_LIST_STATIC_INIT {.given = false, .uids = NULL, .nuids = 0}

/* framework globals */
struct pmix_ptl_base_t {
    bool initialized;
    bool selected;
    pmix_list_t actives;      // pmix_ptl_base_active_t, highest priority first
    pmix_list_t posted_recvs; // list of pmix_ptl_posted_recv_t
    pmix_listener_t listener;
    /* the local transport's listener - the one every process of this
     * release on this host connects to - and the effective uid and gid it
     * was opened as, which the kernel reports to whoever connects */
    pmix_listener_t local_listener;
    uid_t local_uid;
    gid_t local_gid;
    /* ... and the user namespace it was opened in (pmix_util_userns_id),
     * when there is one to name: what PMIX_SERVER_LOCAL_URI says of it */
    bool local_userns_known;
    uint64_t local_userns_dev;
    uint64_t local_userns_ino;
    /* Who the server a connection reaches on the local transport must be,
     * as the kernel reports it: the uid and gid the server that launched
     * us named, when it named them - else our own uid, or one that
     * ptl_base_server_access allows, and root only where the connect was
     * told to take it (a PMIX_SERVER_UID of 0). See
     * pmix_ptl_base_check_server */
    bool server_expect_given;
    uid_t server_expect_uid;
    gid_t server_expect_gid;
    /* The users the caller requires the server to run as (PMIX_SERVER_UID),
     * as the kernel reports it. Given, they replace our own user and
     * ptl_base_server_access as the users whose server we take, and a
     * server the kernel cannot name is refused. For one connect - see
     * pmix_ptl_base_uid_taken and pmix_ptl_base_judge_required */
    pmix_ptl_uid_list_t server_uids;
    /* whether that server said it runs in our user namespace, so that its
     * uid and gid are numbered as the kernel numbers them for us - see
     * pmix_ptl_base_expected_id */
    pmix_ptl_userns_t server_expect_userns;
    /* whether the server may be connected to where the kernel cannot name
     * its user - its address came from a source that vouches for it: the
     * environment it started us with, a URI passed directly, or a file the
     * caller named that passes pmix_ptl_base_named_file_vouches. See
     * pmix_ptl_base_check_server. Set for one connect */
    bool server_release_vouched;
    /* the file the server's address was read from, or else the URI we
     * were given for it, for one connect - for saying which to replace
     * when the server will not take us at that address */
    char *source_file;
    char *source_uri;
    /* A server found through a rendezvous file we searched for, or at a
     * fixed name, is the file's: the kernel must report it running as the
     * file's owner (rndz_owner), and - for a file by pid - as that process
     * (rndz_pid, 0 for none), where the kernel names one. For one connect -
     * see pmix_ptl_base_check_server */
    bool rndz_owner_given;
    uid_t rndz_owner;
    pid_t rndz_pid;
    char *server_access;
    uid_t *access_uids;
    size_t naccess_uids;
    gid_t *access_gids;
    size_t naccess_gids;
    /* why the last blocking connect failed, for saying so */
    int last_connect_errno;
    /* the last error status a server answered a connect with */
    pmix_status_t server_refusal;
    pmix_list_t pending_connections; // pmix_pending_connection_t still reading their connect-ack
    pmix_list_t pending_owners;      // pmix_ptl_pending_owner_t: whose those connections are
    /* The host decides on one tool of a name at a time: a tool whose
     * identity is settled waits here (pmix_pending_connection_t), in the
     * order they arrived, while the host decides on a tool of its name -
     * one on tool_asking, which holds every tool the host is deciding on.
     * A tool that needs an identity has no name, and never waits */
    pmix_list_t tool_queue;
    pmix_list_t tool_asking;
    /* tools the server stopped waiting on the host for, whose answer has
     * yet to arrive - their names are held until it does */
    pmix_list_t tool_late;
    /* the connection tokens PMIx_server_setup_fork gave out, by namespace
     * and rank - see ptl_base_token.c */
    pmix_list_t tokens;
    pmix_list_t connecting;          // pmix_ptl_connect_op_t: our own connects still under way
    size_t max_msg_size;
    char *session_tmpdir;
    char *system_tmpdir;
    /* the host or the caller named the system tmpdir, rather than it
     * defaulting - then a system role's rendezvous file goes there, as it
     * always did, and not in /run/pmix (see ptl_base_rndz.c) */
    bool system_tmpdir_given;
    /* ptl_base_tmpdir_check: "refuse", "warn" or "silent" - see ptl_base_tmpdir.c */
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
    /* the names a tool of a release before v7.0 looks for - flat in the
     * pmix-user directory - written beside the tree only for legacy
     * clients: pmix.<host>.tool.<pid> and pmix.<host>.tool.<namespace> */
    char *legacy_pid_filename;
    char *legacy_nspace_filename;
    char *rendezvous_filename;
    /* the directories we made for the rendezvous file and in place of
     * the system tmpdir, if we made them. The session tmpdir is never
     * ours: the local socket is made in it before any file is written,
     * so it must already exist */
    pmix_ptl_made_dir_t rendezvous_dir;
    pmix_ptl_made_dir_t system_dir;
    bool created_rendezvous_file;
    bool created_sysctrlr_filename;
    bool created_scheduler_filename;
    bool created_system_filename;
    bool created_session_filename;
    bool created_nspace_filename;
    bool created_pid_filename;
    bool created_legacy_pid_filename;
    bool created_legacy_nspace_filename;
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
    int legacy_pid_dirfd;
    int legacy_nspace_dirfd;
    /* the same for the report file, the file it was when we wrote it, and
     * a descriptor on that file, which keeps its identity from passing to
     * another */
    int urifile_dirfd;
    int urifile_fd;
    struct stat urifile_st;
    /* the rendezvous files we wrote - the name, and the file it was when we
     * wrote it, which pmix_ptl_close removes only while it still is - and
     * the lock each holds beside it while we run, if it took one (-1 if
     * not): see PMIX_PTL_LOCK_TAG. One for each of the names above */
#define PMIX_PTL_NLOCKS 10
    int rndz_lockfd[PMIX_PTL_NLOCKS];
    char *rndz_lockname[PMIX_PTL_NLOCKS];
    dev_t rndz_dev[PMIX_PTL_NLOCKS];
    ino_t rndz_ino[PMIX_PTL_NLOCKS];
    bool rndz_lockdir[PMIX_PTL_NLOCKS];  // the lock is in PMIX_PTL_LOCK_DIR
    char *rndz_lockalt[PMIX_PTL_NLOCKS]; // the lock's own name, if not the usual one
    size_t nrndz_lockfd;
    /* support for peers of earlier releases, as the parameters ask:
     * ptl_base_legacy_clients - a server takes clients and tools of them;
     * ptl_base_legacy_servers - a client or tool looks for servers of them
     * where they write their files; ptl_base_legacy_peers - both. And
     * whether this server takes clients and tools of earlier releases, as
     * it settled it at setup_listener, where PMIX_SERVER_LEGACY_PEERS can
     * change it */
    bool legacy_clients_param;
    bool legacy_servers_param;
    bool legacy_peers_param;
    bool legacy_clients;
    /* ptl_base_legacy_search_max_fds: the most descriptors the search for
     * a legacy peer's process looks at, which the server puts in effect
     * when it starts the search thread (0 = no limit) */
    size_t legacy_search_max_fds;
    bool system_tool;
    bool allow_foreign_tools;
    /* the user the host named to PMIx_server_init (PMIX_USERID), and
     * whether it named one. A tool of that uid is not refused as another
     * user's - see tool_settled */
    bool host_uid_given;
    uid_t host_uid;
    bool session_tool;
    /* the ID naming a session-level server's rendezvous file
     * (PMIX_SESSION_RNDZ_ID), and whether one was given */
    uint32_t session_rndz_id;
    bool session_rndz_id_given;
    /* another server of our namespace on this node holds the names we
     * would share with it (PMIX_SERVER_RNDZ_DEFER) - see write_tool_files */
    bool rndz_defer;
    bool tool_support;
    char *if_include;
    char *if_exclude;
    char **ipv4_ports;
    bool disable_ipv4_family;
    char **ipv6_ports;
    bool disable_ipv6_family;
    int max_retries;
    int wait_to_connect;
    int handshake_wait_time;
    int connect_wait; // this connect's bound in seconds, from PMIX_TIMEOUT - 0 if none
    struct timeval connect_deadline; // ...and when, by pmix_ptl_base_monotime, it ends
    int file_wait;    // a connection file not there yet: PMIX_PTL_FILE_WAIT_*
    bool server_named; // the server sent its name in this connect's handshake
    int handshake_max_retries;
    /* how many directories below the system tmpdir a search for a
     * server's rendezvous file descends - see pmix_ptl_base_df_search */
    int search_depth;
    /* the limits on one such search - see PMIX_PTL_MAX_DIR_ENTRIES. Not
     * tuning parameters: they are here so a test can lower them */
    size_t search_max_entries;
    size_t search_max_bytes;
    int search_max_msecs;
    /* seconds a server gives an incoming connection to deliver its whole
     * connect-ack - see pmix_ptl_base_connection_handler */
    int connect_ack_timeout;
    /* the most connections pending_connections may hold, and separately
     * the most tools that may wait on the host (tool_queue and
     * tool_asking), and the most legacy peers that may wait to be
     * looked for, as the max_pending_connections parameter gives it,
     * and as pmix_ptl_base_start_listening works it out from that - 0
     * there means no limit. A uid other than the server's and root's may
     * have at most a quarter of the waiting tools (at least one). See
     * connection_event_handler and tool_settled */
    int max_pending_connections;
    int pending_cap;
    /* the most bytes the payload buffers of the connections on
     * pending_connections may hold between them, as the
     * max_pending_bytes parameter gives it (0 = no limit), and the bytes
     * they hold now. A payload buffer is allocated as its bytes arrive -
     * see read_connect_ack */
    size_t max_pending_bytes;
    size_t pending_bytes;
    /* the most bytes a process keeps queued to send to any one peer it
     * serves, as the max_queued_bytes parameter gives it (0 = no limit).
     * Each peer's own count is pmix_peer_t's queued_bytes - see
     * pmix_ptl_base_queue_full */
    size_t max_queued_bytes;
    /* the tools waiting on the host (tool_queue and tool_asking) of each
     * uid other than the server's and root's, keyed by uid - see
     * tool_settled */
    pmix_hash_table_t tool_uids;
    /* of the tools waiting on the host, those of a uid other than the
     * server's, root's and the host's PMIX_USERID: together they may hold
     * no more than the cap less the quarter kept for those three - see
     * tool_settled */
    size_t foreign_tools;
    /* the queue entries next_tool has looked at, for a test to read */
    size_t tool_queue_visits;
    /* the most any one writev may carry - see send_msg. Not a tuning
     * parameter: it exists so a test can drive the chunking with a small
     * message instead of a 2 GB one */
    size_t max_write;
};
typedef struct pmix_ptl_base_t pmix_ptl_base_t;

/* the default of ptl_base_max_pending_bytes: 16 MiB */
#define PMIX_PTL_MAX_PENDING_BYTES ((size_t) 16 * 1024 * 1024)

/* the default of ptl_base_max_queued_bytes: 64 MiB */
#define PMIX_PTL_MAX_QUEUED_BYTES ((size_t) 64 * 1024 * 1024)

/* Most messages carrying descriptors that may be queued to one peer - see
 * pmix_ptl_base_queue_full(). Not a parameter: a descriptor sent by
 * reference keeps what it names until the message is sent, and nobody
 * could know what value to choose */
#define PMIX_PTL_MAX_QUEUED_FD_MSGS 16

/* The token PMIx_server_setup_fork gives a rank: this many random bytes,
 * in hex in the process's environment under PMIX_PTL_TOKEN_ENV - after the
 * name of the server that made it and a ';' - and sent back in the
 * connect-ack's info under PMIX_PTL_TOKEN_KEY */
#define PMIX_PTL_TOKEN_LEN 16
#define PMIX_PTL_TOKEN_ENV "PMIX_CONNECT_TOKEN"
#define PMIX_PTL_TOKEN_KEY "pmix.ptl.token"

/* The first major release whose clients and tools reach a server on their
 * own host over the local transport. A peer of an earlier one connects
 * over TCP, and is taken only when the server takes legacy clients */
#define PMIX_PTL_LOCAL_MAJOR 7

PMIX_EXPORT extern pmix_ptl_base_t pmix_ptl_base;

/* Tags the line of the same files that carries the server's local
 * transport's URI - the one a process of this release on this host
 * connects to. The first line keeps the address older readers take */
#define PMIX_PTL_LOCAL_URI_TAG "local:"

/* The variable a server puts the same URI in for the processes it starts,
 * followed by ";<uid>:<gid>" - the identity the kernel must report for the
 * server at the far end - and ":<dev>.<ino>", the user namespace those
 * ids are numbered in, where the server can name it. No released reader
 * builds or reads this name */
#define PMIX_PTL_LOCAL_URI_ENV "PMIX_SERVER_LOCAL_URI"

/* Build the value of PMIX_SERVER_LOCAL_URI for our local listener, or
 * NULL if there is none: "<uri>;<uid>:<gid>", and ":<dev>.<ino>" after it
 * naming our user namespace where there is one */
PMIX_EXPORT char *pmix_ptl_base_local_uri_value(void);

/* Split a PMIX_SERVER_LOCAL_URI value into the URI, the uid and gid the
 * server is to be, and the user namespace it is in - *ns_given false
 * when the value names none. PMIX_ERR_BAD_PARAM if it is not that shape */
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_local_uri(const char *value, char **uri,
                                                        uid_t *uid, gid_t *gid, bool *ns_given,
                                                        uint64_t *ns_dev, uint64_t *ns_ino);

/* Whether `kid`, an id the kernel reports for the server at the far end,
 * is `want`, the id the server that started us named in its own user
 * namespace. In ours (PMIX_PTL_USERNS_SAME) the numbers are compared as
 * they are; in another, the kernel's is first translated by `mapfile`
 * (/proc/self/uid_map or gid_map) into our parent namespace's numbering,
 * where the server's is. With no word on it (PMIX_PTL_USERNS_UNSTATED),
 * the two numberings are taken to be one only where the map maps every
 * id to itself */
PMIX_EXPORT bool pmix_ptl_base_expected_id(const char *mapfile, uint32_t kid, uint32_t want,
                                           pmix_ptl_userns_t userns);

/* If the server that started us named its local transport's address, in
 * PMIX_SERVER_LOCAL_URI, give it in *uri (ours to free) and expect the
 * identity it named - PMIX_ERR_NOT_FOUND if it named none. A value that
 * cannot be read is reported, and PMIX_ERR_SILENT returned */
PMIX_EXPORT pmix_status_t pmix_ptl_base_use_local_env(const char *server, char **uri);

/* Whether the server at the far end of the peer's connection is one we
 * may talk to, by what the kernel reports for it - see server_expect_*
 * above. A server that may not be talked to is reported, and
 * PMIX_ERR_INVALID_CRED returned.
 *
 * Only a server on this host is talked to: one over TCP at an address
 * that is not this host's is reported, and PMIX_ERR_UNREACH returned.
 *
 * The kernel's answer is used whenever it names a real user. It cannot
 * when there is no table of TCP connections to ask, or one that cannot be
 * read, or when it reports an id from outside this process's user
 * namespace (see pmix_ptl_base_judge_server). Such a server is connected
 * to only when `vouched` - its address came from a source the user or the
 * launcher answers for (see server_release_vouched) - else it is
 * reported, and PMIX_ERR_INVALID_CRED returned. A client's server always
 * is: it is the one named for it */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_server(pmix_peer_t *peer, bool given, uid_t uid,
                                                     gid_t gid, bool vouched,
                                                     const pmix_ptl_uid_list_t *required);

/* What pmix_ptl_base_judge_server makes of a server */
typedef enum {
    PMIX_PTL_SERVER_OK,          // the kernel names it, and it may be talked to
    PMIX_PTL_SERVER_OK_VOUCHED,  // the kernel cannot name it, and its source vouches for it
    PMIX_PTL_SERVER_WRONG_USER,  // the kernel names it, and it may not be talked to
    PMIX_PTL_SERVER_UNNAMED      // the kernel cannot name it, and nothing vouches for it
} pmix_ptl_judgement_t;

/* The decision pmix_ptl_base_check_server makes, apart from the socket.
 *
 * `answered` says the kernel gave the server's uid (`kuid`), and its gid
 * (`kgid`) when `havegid` - TCP gives none. Its answer can be used when
 * every id it gave is mapped into this process's user namespace, by the
 * map files given (/proc/self/uid_map and gid_map; a map that cannot be
 * read, as off Linux, maps every id). A server it cannot name is judged
 * by `vouched` alone.
 *
 * A named one must be the uid and gid the server that started us gave
 * (`given`), compared as pmix_ptl_base_expected_id compares them for the
 * user namespace the server said it is in (`userns`). Otherwise, where the
 * caller named the users its server must run as (`required`, given), one
 * of those - root only if it is among them; and where it did not, our own
 * user, or a user (or, with a gid, a group) ptl_base_server_access names */
PMIX_EXPORT pmix_ptl_judgement_t pmix_ptl_base_judge_server(const char *uidmap,
                                                            const char *gidmap, bool answered,
                                                            uid_t kuid, bool havegid, gid_t kgid,
                                                            bool given, uid_t uid, gid_t gid,
                                                            pmix_ptl_userns_t userns,
                                                            bool vouched,
                                                            const pmix_ptl_uid_list_t *required);

/* Whether a process connected with us may be made our server
 * (PMIx_tool_set_server), by the rule for connecting to one: it must run as
 * one of the users `required` names (PMIX_SERVER_UID), where given, else as
 * our own or one ptl_base_server_access allows. Shows why not. A server we
 * connected to ourselves was judged then, and is judged here only when the
 * caller names users: that connect may have named others */
PMIX_EXPORT bool pmix_ptl_base_may_serve(const pmix_peer_t *peer,
                                         const pmix_ptl_uid_list_t *required);

/* Whether the connect under way was told to take a server running as
 * root: uid 0 is among its PMIX_SERVER_UID. Asking for a system server is
 * not enough. A uid 0 ptl_base_server_access names is taken apart from
 * this, where no PMIX_SERVER_UID was given */
PMIX_EXPORT bool pmix_ptl_base_root_requested(void);

/* Whether the connect under way takes a server that runs as `uid`: one
 * of the users its PMIX_SERVER_UID names, where it was given - and only
 * those - else our own user or one ptl_base_server_access names */
PMIX_EXPORT bool pmix_ptl_base_uid_taken(uid_t uid);

/* What a judgement becomes when the caller requires the server to run as
 * one of the users `required` names (PMIX_SERVER_UID): one taken stands
 * only if the kernel named the server `kuid` and that is one of them, and
 * one taken because its source vouched for it is refused as unnamed - its
 * uid cannot be checked. A refusal stands */
PMIX_EXPORT pmix_ptl_judgement_t pmix_ptl_base_judge_required(pmix_ptl_judgement_t verdict,
                                                              uid_t kuid,
                                                              const pmix_ptl_uid_list_t *required);

/* Read a PMIX_SERVER_UID value into `list`: a number - one uid - or a
 * string of decimal uids separated by commas, blanks around each allowed.
 * An empty list or entry, or one that is not a uid, is PMIX_ERR_BAD_PARAM
 * and leaves `list` not given. `list` is cleared first */
PMIX_EXPORT pmix_status_t pmix_ptl_base_uid_list_parse(const pmix_value_t *val,
                                                       pmix_ptl_uid_list_t *list);

/* Make `list` not given, freeing what it holds */
PMIX_EXPORT void pmix_ptl_base_uid_list_clear(pmix_ptl_uid_list_t *list);

/* Make `dst` a copy of `src`, clearing it first */
PMIX_EXPORT pmix_status_t pmix_ptl_base_uid_list_copy(pmix_ptl_uid_list_t *dst,
                                                      const pmix_ptl_uid_list_t *src);

/* Whether `list` is given and names `uid` */
PMIX_EXPORT bool pmix_ptl_base_uid_list_has(const pmix_ptl_uid_list_t *list, uid_t uid);

/* `list`'s uids as "a,b,c", for a message; the caller frees it. NULL only
 * when memory is short */
PMIX_EXPORT char *pmix_ptl_base_uid_list_string(const pmix_ptl_uid_list_t *list);

/* Whether a server's file, opened as `st` describes without following a
 * link at its name, can be trusted as a file: a regular file with one name
 * - so the one it was opened by - that only its owner can write. Who that
 * owner must be is the caller's question */
PMIX_EXPORT bool pmix_ptl_base_rndz_file_sound(const struct stat *st);

/* Whether a file the caller named vouches for its server: it is sound
 * (pmix_ptl_base_rndz_file_sound) and owned by the user we were told to
 * expect, or by a user whose server the connect takes
 * (pmix_ptl_base_uid_taken). `uidmap` is the map the first is compared by
 * (/proc/self/uid_map) */
PMIX_EXPORT bool pmix_ptl_base_named_file_vouches(const char *filename, const struct stat *st,
                                                  const char *uidmap);

/* Whether a server at `addr`, reached by `transport`, is on this host - the
 * local transport's always is. One that is not is reported, and
 * PMIX_ERR_UNREACH returned: it is not dialled */
PMIX_EXPORT pmix_status_t pmix_ptl_base_server_on_host(const struct sockaddr_storage *addr,
                                                       const pmix_ptl_module_t *transport);

/* Resolve the ptl_base_server_access value - "users=a:b,groups=c:d",
 * names or numbers - into pmix_ptl_base's lists. Reports and refuses an
 * unknown name, an empty list, or a directive unknown or given twice */
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_server_access(const char *spec);

/* Tag the lines of the same files that list the wire formats (bfrops
 * components) and security mechanisms (psec components) the server can
 * accept a connection with, comma-delimited in its priority order. A
 * process that finds a server through a file - one the server did not
 * start, so no environment tells it what to use - takes the highest of
 * its own that the server lists. */
#define PMIX_PTL_BFROPS_TAG "bfrops:"
#define PMIX_PTL_PSEC_TAG   "psec:"

/* Tags the line of a rendezvous file whose server holds a lock (flock)
 * for as long as it runs on a file of its own, mode 0600, whose place the
 * line's value gives (pmix_ptl_base_lock_name):
 *
 *   "lock:flock"      beside the file - its name with a '.' before it and
 *                     PMIX_PTL_LOCK_SUFFIX after, which no search for
 *                     "pmix.*" files matches. The system roles' files, and
 *                     a file the host names, which sit in directories of
 *                     their own choosing;
 *   "lock:flock-dir"  in the PMIX_PTL_LOCK_DIR directory beside the file,
 *                     under the file's own name. The files of the
 *                     rendezvous tree (PMIX_PTL_RNDZ_*_DIR), whose name -
 *                     a namespace, up to PMIX_MAX_NSLEN - leaves no room
 *                     for anything around it in a name of the file
 *                     system's.
 *
 * A process that can take a lock on that file knows the server is gone -
 * whatever pid namespace, container or jail it ran in, which a pid cannot
 * say. Only the server's user can open it, so no other can hold the lock
 * in its place. A file without the line, from an earlier release, says
 * nothing of the kind */
#define PMIX_PTL_LOCK_TAG       "lock:"
#define PMIX_PTL_LOCK_FLOCK     "flock"
#define PMIX_PTL_LOCK_FLOCK_DIR "flock-dir"
/* "lock:flock-at:<name>": the lock file is <name>, in the rendezvous
 * file's directory - ".<file>.lock." and PMIX_PTL_LOCK_ALT_HEX hex digits,
 * where a file the server may not use is at ".<file>.lock" */
#define PMIX_PTL_LOCK_FLOCK_AT  "flock-at:"
#define PMIX_PTL_LOCK_ALT_HEX   16
#define PMIX_PTL_LOCK_SUFFIX    ".lock"
#define PMIX_PTL_LOCK_DIR       ".lock"

/* The most a reader takes from a contact file it found rather than was
 * given: one larger is not a server's, and no more lines than these are
 * read past the ones taken by position */
#define PMIX_PTL_MAX_CONN_FILE  (64 * 1024)

/* Open `filename` for reading if it is a regular file: without following
 * a symbolic link at the name, without waiting on a FIFO or device there
 * (the open is O_NONBLOCK, and the descriptor is then checked with
 * fstat), close-on-exec, and - when `max` is positive - no larger than
 * `max` bytes. NULL with errno set otherwise: EINVAL for a file that is
 * not regular, EFBIG for one larger than `max`, and the open's errno -
 * ELOOP (EMLINK on some BSDs) for a symbolic link - for the rest */
PMIX_EXPORT FILE *pmix_ptl_base_open_regular(const char *filename, off_t max);
#define PMIX_PTL_MAX_TAG_LINES  64

/* The limits on one search of a directory for servers' files: the entries
 * looked at in each directory, the bytes read from the files found, and
 * the time, in milliseconds, the search runs. At any of them the search
 * ends with what it has found. */
#define PMIX_PTL_MAX_DIR_ENTRIES  ((size_t) 64 * 1024)
#define PMIX_PTL_MAX_SEARCH_BYTES ((size_t) 4 * 1024 * 1024)
#define PMIX_PTL_MAX_SEARCH_MSECS 2000

/* A line of a contact file, as pmix_getline reads one - NULL at the end,
 * on a read error or a NUL byte - taken from what is left of *budget
 * bytes: NULL once it is spent, however the file grows while it is read.
 * A last line without a newline that ends exactly as the budget does is
 * dropped; no server writes one. Set *budget to PMIX_PTL_MAX_CONN_FILE
 * before the first. Caller frees */
PMIX_EXPORT char *pmix_ptl_base_getline(FILE *fp, size_t *budget);

/* What the lock beside the rendezvous file `name` (relative to dirfd, or
 * AT_FDCWD), owned by `owner`, says of its server, when its lock line's
 * value (`lock`, NULL if it has none) says it holds one: GONE when
 * nothing holds it, HELD when something does, UNKNOWN when it says
 * nothing - no such line, a lock file this process holds itself (its own
 * server's, which is not opened), one it cannot open or that is not the
 * server's, or a lock it cannot take for another reason */
typedef enum {
    PMIX_PTL_LOCK_UNKNOWN,
    PMIX_PTL_LOCK_GONE,
    PMIX_PTL_LOCK_HELD
} pmix_ptl_lock_state_t;
PMIX_EXPORT pmix_ptl_lock_state_t pmix_ptl_base_lock_state(int dirfd, const char *name,
                                                          uid_t owner, const char *lock);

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

/* Whether the server that wrote a rendezvous file is gone. Its lock says,
 * when it has one. A file with no lock line - one of an earlier release -
 * is judged by the pid it records instead (`pid`, 0 if it has none):
 * rendezvous files are a node's own, so that is a process here. One with
 * the line that the lock does not settle is kept */
PMIX_EXPORT bool pmix_ptl_base_server_gone(int dirfd, const char *name, uid_t owner,
                                           const char *lock, pid_t pid);

/* The lock file's name for a rendezvous file's - a path, or a name alone:
 * in the PMIX_PTL_LOCK_DIR directory beside it when `in_dir`, else beside
 * it. Caller frees; NULL if out of memory */
PMIX_EXPORT char *pmix_ptl_base_lock_name(const char *name, bool in_dir);

/* The same, for a lock that has a name of its own (`alt`, as
 * pmix_ptl_base_take_lock gave it) when alt is not NULL */
PMIX_EXPORT char *pmix_ptl_base_lock_path(const char *name, bool in_dir, const char *alt);

/* Whether `alt` is a name pmix_ptl_base_take_lock could have given the
 * lock of the rendezvous file `name` (a path, or a name alone): the
 * file's name in the same directory, ".<file>.lock." before it and
 * PMIX_PTL_LOCK_ALT_HEX lower-case hex digits after, and nothing else */
PMIX_EXPORT bool pmix_ptl_base_lock_alt_ok(const char *name, const char *alt);

/* Take and hold the lock file for the rendezvous file `name` in dirfd:
 * our own, created 0600 if it is not there. The descriptor;
 * PMIX_PTL_LOCK_BUSY when another server holds it - a reader's moment
 * with it is waited out; or -1 when the name is not ours to use, or the
 * file system does not lock, in which case a lock file this call made,
 * or one of ours there already, is removed. Beside the file (not
 * `in_dir`), a file at the lock's name that we may not use - another
 * user's, a link, one others can open - does not stop us: a lock file
 * of a name of our own is made instead, and *alt is that name (caller
 * frees). *alt is NULL otherwise */
#define PMIX_PTL_LOCK_BUSY -2
PMIX_EXPORT int pmix_ptl_base_take_lock(int dirfd, const char *name, bool in_dir, char **alt);

typedef struct {
    pmix_list_item_t super;
    int sd;
    char *nspace;
    pmix_rank_t rank;
    char *uri;
    char *version;
    char *local_uri; // the server's local transport's address, if its file listed one
    char *bfrops;    // the server's wire formats, if its file listed them
    char *psec;      // the server's security mechanisms, if its file listed them
    bool vouched;    // its file says it may be connected to unnamed - see pmix_ptl_base_check_server
    bool owner_known; // the file was opened, and its owner is...
    uid_t owner;      // ...this user - see pmix_ptl_base.rndz_owner_given
    char *file;       // the file it was read from
    bool gone;        // read from a fixed name, and the file says its server is gone
} pmix_connection_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_connection_t);

/* Choose the wire format and security mechanism `peer` - a server found
 * through `cn` - will be spoken to with: the highest of ours that the
 * server lists (our own mechanism if it is listed). A server whose file
 * lists none (an older release) is matched by its version for the wire
 * format, which assumes it runs every format named for a release up to
 * its own, and gets munge if we have it, else native. Returns PMIX_ERR_NOT_SUPPORTED when the two have
 * nothing in common, so the connection is not attempted.
 * For our primary server our own modules change with the server's, as a
 * client's do when its server's environment names them. */
PMIX_EXPORT pmix_status_t pmix_ptl_base_select_compat(struct pmix_peer_t *peer,
                                                     pmix_connection_t *cn);

/* API stubs */
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_notification_cbfunc(pmix_ptl_cbfunc_t cbfunc);
/* Check, without acting on any of them, the directives
 * pmix_ptl_base_connect_to_peer consumes. PMIX_ERR_BAD_PARAM means one of
 * them is malformed - no connection could be attempted with it, so the
 * caller's PMIX_TOOL_CONNECT_OPTIONAL does not apply. */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_connect_directives(const pmix_info_t info[],
                                                                 size_t ninfo);

PMIX_EXPORT pmix_status_t pmix_ptl_base_connect_to_peer(struct pmix_peer_t *peer,
                                                        pmix_info_t info[], size_t ninfo,
                                                        char **suri);
/* The non-blocking form of pmix_ptl_base_connect_to_peer - see
 * pmix_ptl_connect_to_peer_nb_fn_t in ptl.h for the contract. Locating the
 * server is the same synchronous walk; everything from the connect() on is
 * driven by events on the progress thread. */
PMIX_EXPORT pmix_status_t pmix_ptl_base_connect_to_peer_nb(struct pmix_peer_t *peer,
                                                           pmix_info_t info[], size_t ninfo,
                                                           pmix_ptl_connect_nb_cbfunc_t cbfunc,
                                                           void *cbdata);
/* A client's connect_to_peer - see ptl_base_client.c */
PMIX_EXPORT pmix_status_t pmix_ptl_base_client_connect_to_peer(struct pmix_peer_t *peer,
                                                               pmix_info_t info[], size_t ninfo,
                                                               char **suri);
/* A tool's setup_listener - see ptl_base_tool.c */
PMIX_EXPORT pmix_status_t pmix_ptl_base_tool_setup_listener(pmix_info_t info[], size_t ninfo);
/* Start the event-driven connect to a located server. Takes ownership of
 * nspace, suri and iptr only when it returns PMIX_SUCCESS - after which
 * cbfunc is called exactly once, and never from inside this call. */
PMIX_EXPORT pmix_status_t pmix_ptl_base_start_connection(pmix_peer_t *peer, char *nspace,
                                                         pmix_rank_t rank, char *suri,
                                                         pmix_info_t *iptr, size_t niptr,
                                                         pmix_ptl_connect_nb_cbfunc_t cbfunc,
                                                         void *cbdata);
/* Complete every connect still under way with PMIX_ERR_NOT_AVAILABLE.
 * Only for finalize, once the progress thread has stopped. */
PMIX_EXPORT void pmix_ptl_base_abandon_connects(void);
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_uri_file(char *filename,
                                                       bool optional,
                                                       pmix_list_t *connections);
/* As pmix_ptl_base_parse_uri_file, for a file at one of the fixed
 * rendezvous names (pmix.sys.<host>, pmix.sched.<host>,
 * pmix.sysctrlr.<host>): the file is used only if it is a regular file */
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_rndz_file(char *filename,
                                                        bool optional,
                                                        pmix_list_t *connections);

/* The servers whose files are at the system role's name `name` in the
 * directories one is written in, in the order those are looked in - only
 * sound files, of users whose system server this process takes, and the
 * one to take is first: see pmix_ptl_base_running_first. Leaves
 * `connections` empty when there is none; an error only for want of
 * memory */
PMIX_EXPORT pmix_status_t pmix_ptl_base_find_system(const char *name, pmix_list_t *connections);
/* Where there is more than one connection, move the first whose server is
 * not found to be gone to the front, leaving the rest in order. None is
 * moved when all are. A server is gone when its file says so, or when
 * nothing accepts connections at its local socket: that is connected to,
 * and closed with nothing sent, only for a server whose wire formats and
 * security mechanisms this process has one of */
PMIX_EXPORT void pmix_ptl_base_running_first(pmix_list_t *connections);

/* The address a URI names, from the transport whose scheme it has.
 * PMIX_ERR_NOT_SUPPORTED if no transport in use speaks it */
PMIX_EXPORT pmix_status_t pmix_ptl_base_setup_connection(char *uri,
                                                         struct sockaddr_storage *connection,
                                                         size_t *len);
/* The same, also giving the transport whose scheme the URI has, when
 * transport is not NULL */
PMIX_EXPORT pmix_status_t pmix_ptl_base_uri_to_addr(const char *uri,
                                                    struct sockaddr_storage *connection,
                                                    size_t *len, pmix_ptl_module_t **transport);
/* The tools holding a connection while they wait on the host: queued for
 * it, or being decided on */
PMIX_EXPORT size_t pmix_ptl_base_waiting_tools(void);
/* ... of them, those of this uid - kept only for uids other than the
 * server's and root's, so 0 for those */
PMIX_EXPORT size_t pmix_ptl_base_waiting_tools_of(uid_t uid);
/* Whether a connection waiting on the host, or not yet done with, is a
 * tool of this namespace. Call it on the progress thread */
PMIX_EXPORT bool pmix_ptl_base_nspace_waiting(const char *nspace);
/* Whether uid is on the host's side: root, the server's own, or the
 * PMIX_USERID the host gave PMIx_server_init. Tools of other uids are
 * foreign */
PMIX_EXPORT bool pmix_ptl_base_host_side_uid(uid_t uid);
/* Count pnd among its uid's waiting tools as it joins tool_queue - and
 * among pmix_ptl_base.foreign_tools when its uid is not on the host's
 * side - and stop counting it once it is on neither list. Each is done at
 * most once */
PMIX_EXPORT void pmix_ptl_base_count_tool(pmix_pending_connection_t *pnd);
PMIX_EXPORT void pmix_ptl_base_uncount_tool(pmix_pending_connection_t *pnd);
/* Give proc a token: make one, keep it, and put it in *env - or, for a
 * process with no rank of its own, take any it inherited out of *env */
PMIX_EXPORT pmix_status_t pmix_ptl_base_make_token(const pmix_proc_t *proc, char ***env);
/* Give a registered rank that has no token one that nobody is handed, so
 * that until it is prepared nothing is taken for it */
PMIX_EXPORT pmix_status_t pmix_ptl_base_reserve_token(const pmix_proc_t *proc);
/* Whether `given` is the token kept for the rank: PMIX_SUCCESS if it is,
 * or if the rank has none - it was neither registered nor prepared;
 * PMIX_ERR_INVALID_CRED if not */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_token(const char *nspace, pmix_rank_t rank,
                                                    const char *given);
/* The same, for a connection whose far end the kernel reports as process
 * `pid` (0 if it reports none). A rank's token bound to a pid is taken
 * only from that pid, and - where its start time was read as it was
 * bound - only while that pid is held by the process that started then:
 * otherwise it is PMIX_ERR_INVALID_CRED, or PMIX_ERR_OUT_OF_RESOURCE when
 * this process could not read the start time for want of descriptors or
 * memory. A pid of 0 is not compared */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_token_from(const char *nspace, pmix_rank_t rank,
                                                         const char *given, pid_t pid);
/* Bind the rank's token to `pid` - the kernel's pid for the first client
 * connection accepted with it, or the process found holding the TCP
 * connection of a client of an earlier release - and to `*start`, when
 * that process started as pmix_util_proc_start() read it when the pid was
 * learned - for a client of an earlier release; NULL if it was not, as
 * for a client of this release: then the pid alone is compared - if `given`
 * is still the rank's token and it is not bound yet. Nothing is done for
 * a pid of 0 */
PMIX_EXPORT void pmix_ptl_base_bind_token(const char *nspace, pmix_rank_t rank,
                                          const char *given, pid_t pid, const uint64_t *start);
/* Leave the rank's token, but no longer bound to any pid */
PMIX_EXPORT void pmix_ptl_base_unbind_token(const char *nspace, pmix_rank_t rank);
/* The pid the rank's token is bound to, or 0 if it is not bound or the
 * rank has no token */
PMIX_EXPORT pid_t pmix_ptl_base_token_pid(const char *nspace, pmix_rank_t rank);
/* Whether the rank has a token - it was registered or prepared */
PMIX_EXPORT bool pmix_ptl_base_rank_has_token(const char *nspace, pmix_rank_t rank);
/* The token in a PMIX_PTL_TOKEN_ENV value - "<server nspace>.<server
 * rank>;<hex>" - if that names the server nspace.rank, else NULL. The
 * answer points into `value` */
PMIX_EXPORT const char *pmix_ptl_base_token_for(const char *value, const char *nspace,
                                                pmix_rank_t rank);
/* Zero a token held as a string, or every token in an info array, before
 * it is freed */
PMIX_EXPORT void pmix_ptl_base_wipe(void *p, size_t len);
PMIX_EXPORT void pmix_ptl_base_wipe_token(char *s);
PMIX_EXPORT void pmix_ptl_base_wipe_token_info(pmix_info_t *info, size_t ninfo);
/* Zero a connect-ack buffer of a connecting process - the packed info, or
 * the whole message - before it is released, and hand it to
 * pmix_ptl_base_wiped_hook if that is set. A NULL `p` is ignored */
PMIX_EXPORT void pmix_ptl_base_wipe_released(void *p, size_t len);
/* For a test: called by pmix_ptl_base_wipe_released with each buffer it
 * has zeroed, before the buffer is freed. NULL (the default) calls
 * nothing */
PMIX_EXPORT extern void (*pmix_ptl_base_wiped_hook)(const void *p, size_t len);
/* Forget the rank's token - every rank's, for PMIX_RANK_WILDCARD */
PMIX_EXPORT void pmix_ptl_base_drop_tokens(const char *nspace, pmix_rank_t rank);
/* Add the token in our environment to a connect-ack's info - replacing
 * *info and *ninfo - if it is the server nspace.rank's */
PMIX_EXPORT pmix_status_t pmix_ptl_base_add_token(pmix_info_t **info, size_t *ninfo,
                                                  const char *nspace, pmix_rank_t rank);
/* Whether a peer's address is this host's: a loopback address, or the
 * address of one of this host's interfaces */
PMIX_EXPORT bool pmix_ptl_base_addr_on_host(const struct sockaddr_storage *addr);

/* Record in peer->kgroups the groups of the process at the far end of
 * peer->sd, a connection on the local socket, as the kernel reports them:
 * its effective gid, and its groups with that gid among them where the
 * kernel gives a list. A TCP connection, or one the kernel names no one
 * for, records nothing. PMIX_ERR_NOMEM with no memory to keep the list;
 * otherwise PMIX_SUCCESS */
PMIX_EXPORT pmix_status_t pmix_ptl_base_read_groups(pmix_peer_t *peer);

/* Every socket PMIx creates or accepts is the library's alone: it is set
 * close-on-exec, so a program the process execs - or a child it forks
 * and execs - does not inherit a connection it cannot use, and keep it
 * open after the process that made it is gone; and it is given
 * pmix_ptl_base_set_nosigpipe() */
PMIX_EXPORT void pmix_ptl_base_own_socket(int sd);

/* Have the local transport open lt's socket and make its URI */
PMIX_EXPORT pmix_status_t pmix_ptl_base_listen_local(pmix_info_t info[], size_t ninfo,
                                                     pmix_listener_t *lt);
/* Have the highest-priority transport that listens open lt's socket and
 * make its URI */
PMIX_EXPORT pmix_status_t pmix_ptl_base_listen(pmix_info_t info[], size_t ninfo,
                                               pmix_listener_t *lt);
/* Replace a string global from a directive, which must be a non-NULL
 * PMIX_STRING. Returns false, with *rc set, if it cannot be used */
PMIX_EXPORT bool pmix_ptl_base_replace_string(const pmix_info_t *info, char **target, int *rc);

PMIX_EXPORT pmix_status_t pmix_ptl_base_create_listener(pmix_info_t info[], size_t ninfo);
PMIX_EXPORT void pmix_ptl_base_start_listening(void);
PMIX_EXPORT void pmix_ptl_base_stop_listening(void);
PMIX_EXPORT void pmix_ptl_base_drop_pending_connection(pmix_pending_connection_t *pnd,
                                                       pmix_status_t why);
/* Whose the connections on pmix_ptl_base.pending_connections are: one of
 * these for each uid the kernel gives for a local-socket peer, and one,
 * whose uid is not known, for every connection whose user is not known
 * until its credential is checked - all those over TCP. It exists while a
 * connection of its owner is on that list */
typedef struct {
    pmix_list_item_t super;
    bool known;
    uid_t uid;
    size_t count; // its connections on the list
    size_t bytes; // the payload bytes they hold
} pmix_ptl_pending_owner_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_ptl_pending_owner_t);

/* Put a connection just accepted on pmix_ptl_base.pending_connections,
 * counted for its owner, and take one off, complete or not */
PMIX_EXPORT pmix_status_t pmix_ptl_base_add_pending(pmix_pending_connection_t *pnd);
PMIX_EXPORT void pmix_ptl_base_remove_pending(pmix_pending_connection_t *pnd);
/* The connection to drop to make room for pnd, which is on the list and
 * asks for `more` payload bytes - or, when that is 0, for its place on the
 * list: the oldest of the owner that has the most, pnd counted. So an
 * owner makes room out of its own unless another has more than it. Of
 * owners that have as much, pnd's own goes first, if it has another
 * connection to give. NULL when only pnd itself could make the room */
PMIX_EXPORT pmix_pending_connection_t *
pmix_ptl_base_pending_to_drop(pmix_pending_connection_t *pnd, size_t more);
/* At finalize, with the progress thread stopped: refuse every connection
 * the host was asked about and that has not been decided, telling its peer
 * PMIX_ERR_UNREACH, and release it. The host may still answer: that then
 * does nothing. And free what the host was given to answer with, once it
 * can no longer use it */
PMIX_EXPORT void pmix_ptl_base_abandon_host_requests(void);
PMIX_EXPORT void pmix_ptl_base_free_host_request(pmix_pending_connection_t *pnd);
/* Take pnd's payload buffer out of pmix_ptl_base.pending_bytes - when it is
 * freed, or taken off the connection to be parsed */
PMIX_EXPORT void pmix_ptl_base_uncount_payload(pmix_pending_connection_t *pnd);
/* What the listener does when accept() on lt fails with err: nothing for an
 * error that concerns only the connection, a pause and a retry a second
 * later for anything else, and a stop once the retries of an error that
 * does not clear on its own run out. Runs on the progress thread */
PMIX_EXPORT void pmix_ptl_base_accept_failed(pmix_listener_t *lt, int err);

/* base support functions */
/* Build the port array a listener scans from a list or range. NULL, an
 * unparseable value and the "-1" wildcard all yield the ephemeral port.
 * Any array already at *ports is freed first. */
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_ports(const char *spec, char ***ports);
PMIX_EXPORT pmix_status_t pmix_ptl_base_setup_fork(const pmix_proc_t *proc, char ***env);
PMIX_EXPORT void pmix_ptl_base_send_handler(int sd, short flags, void *cbdata);

/* recv() of what a socket has, up to size bytes, closing any descriptors
 * that came with them: where the kernel does not discard those there is no
 * room for (macOS), a plain recv() leaves them open with no way to find them */
PMIX_EXPORT ssize_t pmix_ptl_base_recv_no_fds(int sd, void *buf, size_t size);

/* Drain everything already queued for this peer onto its socket before that
 * socket is closed in an orderly teardown.  Bounded and best-effort - see
 * the definition. */
PMIX_EXPORT void pmix_ptl_base_flush_sends(pmix_peer_t *peer);
PMIX_EXPORT void pmix_ptl_base_recv_handler(int sd, short flags, void *cbdata);
/* If a peer's socket has closed, or been reset, before its receive handler
 * has run to see it, handle the loss now, as the handler would, and return
 * true - the peer may have been released. A socket with unread data on it,
 * or one that reports any other error, is live: returns false. Progress
 * thread only */
PMIX_EXPORT bool pmix_ptl_base_reap_if_closed(pmix_peer_t *peer);
/* Whether the other end of a socket has closed it, or reset it - looked at
 * without taking anything from it. Unread data, and any other error, is a
 * socket still open. A blocking socket is not looked at where the look
 * could wait: false */
PMIX_EXPORT bool pmix_ptl_base_sd_closed(int sd);

/* Complete the requests waiting on a reply from peer - none is coming -
 * with an empty buffer, which their callbacks read as no reply */
PMIX_EXPORT void pmix_ptl_base_complete_recvs(pmix_peer_t *peer);

/* The bound, in seconds, on the connect being made: the caller's
 * PMIX_TIMEOUT, else ptl_base_handshake_wait_time. 0 is no bound */
PMIX_EXPORT int pmix_ptl_base_connect_wait(void);
/* Read the PMIX_TIMEOUT of a connect, or of an init that makes one: its
 * bound in `secs`, 0 with none, and when it ends in `deadline`.
 * PMIX_ERR_BAD_PARAM for one that is not a count of seconds */
PMIX_EXPORT pmix_status_t pmix_ptl_base_read_timeout(const pmix_info_t *info, size_t ninfo,
                                                     int *secs, struct timeval *deadline);
/* The time left until `deadline`, 0 once it has passed */
PMIX_EXPORT void pmix_ptl_base_time_left(const struct timeval *deadline, struct timeval *left);
/* How long the next step of the connect being made may take: what is left
 * of the caller's PMIX_TIMEOUT, else ptl_base_handshake_wait_time. False
 * where there is no bound */
PMIX_EXPORT bool pmix_ptl_base_connect_left(struct timeval *left);
/* Whether the connect being made has used up its caller's PMIX_TIMEOUT -
 * never, where it has none */
PMIX_EXPORT bool pmix_ptl_base_connect_expired(void);
/* Read and send for the connect being made, blocking. With a PMIX_TIMEOUT,
 * PMIX_ERR_TIMEOUT once that has passed, however the bytes came; without
 * one, as pmix_ptl_base_recv_blocking and pmix_ptl_base_send_blocking */
PMIX_EXPORT pmix_status_t pmix_ptl_base_connect_recv(int sd, char *data, size_t size);
PMIX_EXPORT pmix_status_t pmix_ptl_base_connect_send(int sd, char *ptr, size_t size);
/* Wait for the reply to the request just sent with PMIX_PTL_SEND_RECV,
 * whose callback is given `cb` and wakes its lock - until `deadline`,
 * where that is not NULL. Past it cb->status is PMIX_ERR_TIMEOUT, and a
 * reply that comes later is dropped without its callback being called, so
 * cb may then be destructed. Not from the progress thread */
PMIX_EXPORT void pmix_ptl_base_wait_reply(pmix_cb_t *cb, const struct timeval *deadline);
/* The time now, on a clock that only goes forward where there is one */
PMIX_EXPORT void pmix_ptl_base_monotime(struct timeval *tv);
/* Tell the host that `proc`, which it accepted, is not connected: the
 * PMIX_ERR_LOST_CONNECTION it is given for any process that leaves
 * without finalizing. `cbfunc`, if given, is called on the progress
 * thread once the host's handlers have been given the notice - or at once
 * if it could not be raised. Progress thread only */
PMIX_EXPORT void pmix_ptl_base_report_not_connected(const pmix_proc_t *proc,
                                                    pmix_op_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void pmix_ptl_base_process_msg(int fd, short flags, void *cbdata);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_nonblocking(int sd);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_blocking(int sd);

/* A write to a socket whose peer has reset raises SIGPIPE, and its
 * default action ends the process - the host's or the application's, not
 * a library's to decide. So nothing PMIx writes may raise it: every send
 * passes PMIX_PTL_NOSIGNAL, and every socket PMIx creates or accepts is
 * given pmix_ptl_base_set_nosigpipe(), for a platform whose sends take no
 * such flag. */
#ifdef MSG_NOSIGNAL
#    define PMIX_PTL_NOSIGNAL MSG_NOSIGNAL
#else
#    define PMIX_PTL_NOSIGNAL 0
#endif
PMIX_EXPORT void pmix_ptl_base_set_nosigpipe(int sd);
/* writev() that cannot raise SIGPIPE */
PMIX_EXPORT ssize_t pmix_ptl_base_writev(int sd, struct iovec *iov, int iovcnt);
PMIX_EXPORT pmix_status_t pmix_ptl_base_send_blocking(int sd, char *ptr, size_t size);
PMIX_EXPORT pmix_status_t pmix_ptl_base_recv_blocking(int sd, char *data, size_t size);
PMIX_EXPORT pmix_status_t pmix_ptl_base_connect(struct sockaddr_storage *addr, pmix_socklen_t len,
                                                int *fd);
PMIX_EXPORT void pmix_ptl_base_connection_handler(int sd, short args, void *cbdata);
/* The uid the kernel gives for the owner of a TCP peer's end of its
 * connection, as pmix_util_getid_tcp() answers. A server's listener has
 * asked it on the search thread before the peer is validated, and this is
 * that answer - a security module calls this, never
 * pmix_util_getid_tcp(), which can read the whole table of the host's TCP
 * connections */
PMIX_EXPORT pmix_status_t pmix_ptl_base_tcp_owner(struct pmix_peer_t *peer, uid_t *uid);
#if PMIX_ENABLE_LEGACY_CLIENTS
/* The thread that looks for the owner of the connection of a client or
 * tool of an earlier release, and then for the process holding it, so the
 * progress thread does not wait on either search. It runs only in a server that takes such peers:
 * started with the TCP listener, and stopped - every search still under
 * way dropped, its peer told PMIX_ERR_UNREACH - with the listeners.
 * Stopping one never started does nothing */
#    define PMIX_PTL_LEGACY_SEARCH_THREAD "PMIX-LEGACY-SEARCH"
PMIX_EXPORT pmix_status_t pmix_ptl_base_start_legacy_search(void);
PMIX_EXPORT void pmix_ptl_base_stop_legacy_search(void);
/* For the unit tests alone, and nothing outside a test's own code sets
 * it: microseconds each search for a process waits before it starts, and
 * each look-up of a connection's owner */
PMIX_EXPORT extern unsigned int pmix_ptl_base_legacy_search_test_delay;
PMIX_EXPORT extern unsigned int pmix_ptl_base_owner_search_test_delay;
#endif
PMIX_EXPORT pmix_status_t pmix_ptl_base_setup_listener(pmix_info_t info[], size_t ninfo);
PMIX_EXPORT bool pmix_ptl_base_peer_is_earlier(pmix_peer_t *peer, uint8_t major, uint8_t minor,
                                               uint8_t release);
/* add a PMIX_SERVER_INFO_ARRAY to a list of pmix_kval_t for each server on
 * this node the caller might connect to. PMIX_ERR_NOT_FOUND if there are none */
PMIX_EXPORT pmix_status_t pmix_ptl_base_query_servers(pmix_list_t *results);
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_uri(const char *evar, char **nspace,
                                                  pmix_rank_t *rank, char **suri);
/* Split a version string into major, minor and release: each from 0 to
 * 254, a component the string does not carry being 0. Anything else -
 * no number where one belongs, a component larger than 254 - is
 * PMIX_ERR_BAD_PARAM, with all three reported as 0. 255 is
 * PMIX_MAJOR_WILDCARD (and the minor and release wildcards), which no
 * version string sets */
PMIX_EXPORT pmix_status_t pmix_ptl_base_parse_version(const char *vers, uint8_t *major,
                                                      uint8_t *minor, uint8_t *release);
/* Search dirname and the directories below it for rendezvous files. With
 * exact, a file's name must be the whole of prefix; otherwise it need
 * only begin with it. */
/* Where rendezvous files are written and looked for - see
 * ptl_base_rndz.c */
#define PMIX_PTL_USER_DIR_PREFIX "pmix-user."

/* "<system tmpdir>/pmix-user.<uid>" - NULL if out of memory */
PMIX_EXPORT char *pmix_ptl_base_user_dir(uid_t uid);

/* The rendezvous tree. In a server's pmix-user directory (or its
 * $XDG_RUNTIME_DIR/pmix) the files tools find it by are
 *
 *     <host>/session/<rendezvous ID>
 *     <host>/pid/<pid>
 *     <host>/ns/<namespace>
 *
 * each with its lock in a PMIX_PTL_LOCK_DIR directory beside it. What the
 * directories above a file say, its name does not repeat: every component
 * is held to its own limit - a host name, or a namespace of at most
 * PMIX_MAX_NSLEN, which is exactly the longest name most file systems
 * take - and the whole stays far inside PATH_MAX. The host keeps the
 * servers of several nodes apart where the system tmpdir is shared. The
 * directories are made as the pmix-user directory is, and are left in
 * place at finalize, as it is */
#define PMIX_PTL_RNDZ_SESSION_DIR "session"
#define PMIX_PTL_RNDZ_PID_DIR     "pid"
#define PMIX_PTL_RNDZ_NSPACE_DIR  "ns"

/* Whether `name` can be a directory or file of the rendezvous tree: not
 * empty, not "." or "..", no separator, and not beginning with '.', which
 * would put it among the lock directories */
PMIX_EXPORT bool pmix_ptl_base_rndz_name_ok(const char *name);

/* "<dir>/<host>/<kind>" - NULL if out of memory, or if our host name
 * cannot be a directory of the tree */
PMIX_EXPORT char *pmix_ptl_base_rndz_kind_path(const char *dir, const char *kind);

/* Open the <host>/<kind> directory of the rendezvous tree beneath dirfd -
 * the directory pmix_ptl_base_open_user_dir gave a writer, named `dir` -
 * and the lock directory in it, making each where it is not there: the
 * first two with the pmix-user directory's mode, the lock directory 0700,
 * and each held to the rule the pmix-user directory is. A descriptor on
 * <host>/<kind>, with *path its name; or -1 */
PMIX_EXPORT int pmix_ptl_base_open_kind_dir(int dirfd, const char *dir, const char *kind,
                                            char **path);

/* "$XDG_RUNTIME_DIR/pmix" - NULL when XDG_RUNTIME_DIR is not set or not
 * an absolute path, or out of memory */
PMIX_EXPORT char *pmix_ptl_base_runtime_dir(void);

/* Open this process's own pmix-user directory to write rendezvous files in,
 * making it if it is not there: a directory, not a link, of our euid, that
 * nobody else can write, mode 0700 (0711 when tools of other users are
 * taken). A descriptor, with *path its name. When what is there is not
 * ours, $XDG_RUNTIME_DIR/pmix in its place, made mode 0700 if it is not
 * there, where XDG_RUNTIME_DIR is a directory of our euid nobody else can
 * write - else -1. Either is reported once; with -1 the server writes none
 * of the files that go there, and runs on */
PMIX_EXPORT int pmix_ptl_base_open_user_dir(char **path);

/* The directory a system role's rendezvous file goes in: the system tmpdir
 * the host named; else, for root, /run/pmix or /var/run/pmix; else our own
 * pmix-user directory. As pmix_ptl_base_open_user_dir */
PMIX_EXPORT int pmix_ptl_base_open_system_dir(char **path);

/* The directories a reader looks in for a rendezvous file, in order: for a
 * system role, the system tmpdir if it was named, /run/pmix and
 * /var/run/pmix, root's pmix-user directory, our own user's and our
 * $XDG_RUNTIME_DIR/pmix; for the others, our own user's, our
 * $XDG_RUNTIME_DIR/pmix and root's; and then the pmix-user directories of
 * the users PMIX_SERVER_UID names, where it was given, else of the users
 * ptl_base_server_access names. Root's places - /run/pmix, /var/run/pmix
 * and its pmix-user directory - are looked in only by root, or where
 * pmix_ptl_base_root_requested() (for the others, only the latter). An
 * argv the caller frees */
PMIX_EXPORT char **pmix_ptl_base_rndz_dirs(bool system_role);

/* Whether a URI is a TCP one - by its scheme alone, so that a PMIx built
 * without the tcp transport can still recognize one */
PMIX_EXPORT bool pmix_ptl_base_is_tcp_uri(const char *uri);

/* Whether a reader also walks the whole system tmpdir, as a reader of an
 * earlier release did - only with legacy servers on */
PMIX_EXPORT bool pmix_ptl_base_legacy_walk(void);

/* pmix_ptl_base_df_search, entering at most `depth` levels below dirname */
PMIX_EXPORT pmix_status_t pmix_ptl_base_df_search_depth(char *dirname, char *prefix, bool exact,
                                                        pmix_info_t info[], size_t ninfo,
                                                        bool optional,
                                                        pmix_list_t *connections, int depth);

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
 * is made in them, and report the first directory another user could
 * change. PMIX_ERR_SILENT then, unless ptl_base_tmpdir_check=warn; with
 * "silent", nothing is checked */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_tmpdirs(void);

/* What pmix_ptl_base_open_safe_dir would not go through, and why */
typedef struct {
    char path[PMIX_PATH_MAX];
    uid_t uid;
    mode_t mode;
    const char *why;  // NULL: nothing was judged unsafe
} pmix_ptl_unsafe_dir_t;

/* Open a directory from "/", a component at a time. Each directory on the
 * path, the last included, must pass pmix_ptl_base_judge_dir's rule for
 * one above a tmpdir, and a symbolic link is followed only if root, our
 * own user, or an id from outside our user namespace owns it. Returns a
 * descriptor to open files from (PMIX_O_TRAVERSE), or -1 with errno set:
 * EPERM, and `bad` filled in, where something did not pass */
PMIX_EXPORT int pmix_ptl_base_open_safe_dir(const char *dir, pmix_ptl_unsafe_dir_t *bad);

/* Open the report file. A server running as root opens it from the
 * directory pmix_ptl_base_open_safe_dir gives, unless
 * ptl_base_tmpdir_check says otherwise; one of any other user opens the
 * name as given, a link at the file itself not followed. Returns the
 * descriptor, or -1 with errno and *status set: PMIX_ERR_SILENT if it has
 * been reported */
PMIX_EXPORT int pmix_ptl_base_open_report_file(const char *path, int flags, mode_t mode,
                                               pmix_status_t *status);

/* Whether a system role's rendezvous file is one whose server a reader
 * takes: owned by a user pmix_ptl_base_uid_taken() takes */
PMIX_EXPORT bool pmix_ptl_base_system_owner_ok(const pmix_connection_t *cn);

/* Whether a rendezvous file a search found is one whose server this
 * process takes, by its owner - the uid pmix_ptl_base_check_server then
 * requires the kernel to name for the server: the uid the server that
 * started us named, when it named one; else a user
 * pmix_ptl_base_uid_taken() takes - or, for a server on the local socket
 * and a connect given no PMIX_SERVER_UID, any owner while
 * ptl_base_server_access names a group, which a file's owner does not say.
 * A file whose owner is not known is kept */
PMIX_EXPORT bool pmix_ptl_base_search_owner_ok(const pmix_connection_t *cn);

/* The same question of a file's owner, before the file is read: `local`
 * says whether its server is taken to be on the local socket */
PMIX_EXPORT bool pmix_ptl_base_search_uid_ok(uid_t owner, bool local);

/* Whether a search for servers' files reads a directory `owner` owns:
 * root, our own user, a user whose server this process takes
 * (pmix_ptl_base_search_uid_ok), or an id from outside our user namespace,
 * counted as root as pmix_ptl_base_check_tmpdirs counts it. `uidmap` is
 * the map that says so (/proc/self/uid_map) */
PMIX_EXPORT bool pmix_ptl_base_search_dir_ok(uid_t owner, const char *uidmap);

/* The servers a search found: drop those whose files
 * pmix_ptl_base_search_owner_ok refuses, then PMIX_ERR_NOT_FOUND if none
 * is left, PMIX_ERR_UNREACH (too-many-conns) if those left name more than
 * one server, else PMIX_SUCCESS */
PMIX_EXPORT pmix_status_t pmix_ptl_base_check_found(pmix_list_t *connections);

PMIX_EXPORT pmix_status_t pmix_ptl_base_df_search(char *dirname, char *prefix, bool exact,
                                                  pmix_info_t info[], size_t ninfo, bool optional,
                                                  pmix_list_t *connections);
PMIX_EXPORT pmix_rnd_flag_t pmix_ptl_base_set_flag(size_t *sz);
PMIX_EXPORT pmix_status_t pmix_ptl_base_make_connection(pmix_peer_t *peer, char *suri,
                                                        pmix_info_t *iptr, size_t niptr);
PMIX_EXPORT pmix_status_t pmix_ptl_base_complete_connection(pmix_peer_t *peer, char *nspace,
                                                            pmix_rank_t rank);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_timeout(pmix_peer_t *peer, struct timeval *save,
                                                    pmix_socklen_t *sz, bool *sockopt);
PMIX_EXPORT pmix_status_t pmix_ptl_base_client_handshake(pmix_peer_t *peer, pmix_status_t reply);
PMIX_EXPORT pmix_status_t pmix_ptl_base_tool_handshake(pmix_peer_t *peer, pmix_status_t rp);
PMIX_EXPORT pmix_status_t pmix_ptl_base_set_peer(pmix_peer_t *peer, char **evar);
PMIX_EXPORT char *pmix_ptl_base_get_cmd_line(void);

PMIX_EXPORT char *pmix_ptl_base_peer_type(pmix_peer_t *peer);

END_C_DECLS

#endif
