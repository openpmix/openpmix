/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2015      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016-2020 IBM Corporation.  All rights reserved.
 * Copyright (c) 2016-2018 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 */

#ifndef PMIX_SERVER_OPS_H
#define PMIX_SERVER_OPS_H

#include <stddef.h>
#include <unistd.h>
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif

#include "src/include/pmix_config.h"
#include "pmix_common.h"
#include "pmix_server.h"

#include "src/class/pmix_hotel.h"
#include "src/include/pmix_globals.h"
#include "src/include/pmix_types.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_hash.h"

#define PMIX_IOF_HOTEL_SIZE 256
#define PMIX_IOF_MAX_STAY   300000000

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_server_trkr_t *trk;
} pmix_trkr_caddy_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_trkr_caddy_t);

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *peer;
    char *nspace;
    pmix_status_t status;
    pmix_status_t *codes;
    size_t ncodes;
    /* number of leading entries of "codes" that this request marked as
     * newly active - the only ones an event registration may give back
     * if its host up-call is subsequently refused */
    size_t nactive;
    /* the identifier an event registration gave the store entries it
     * added, so a refusal can remove exactly those entries */
    uint64_t regid;
    pmix_proc_t proc;
    pmix_proc_t *procs;
    size_t nprocs;
    uid_t uid;
    gid_t gid;
    void *server_object;
    int nlocalprocs;
    uint32_t sessionid;
    pmix_info_t *info;
    size_t ninfo;
    pmix_resource_unit_t *units;
    size_t nunits;
    bool copied;
    char **keys;
    pmix_app_t *apps;
    size_t napps;
    pmix_iof_channel_t channels;
    pmix_iof_flags_t flags;
    /* nothing in the spawn request decided which output channels the child
     * job should have forwarded, so the child inherits its parent's - see
     * pmix_server_spawn_parser() and pmix_server_process_iof() */
    bool inherit_iof;
    /* the requester is a tool, so the channels a spawn request named are
     * forwarded to it rather than inherited - see pmix_server_process_iof().
     * Taken when the request is parsed */
    bool iof_to_requester;
    bool xoff;      // IOF flow control: suspend (true) or resume (false)
    pmix_byte_object_t *bo;
    size_t nbo;
    pmix_op_cbfunc_t opcbfunc;
    pmix_dmodex_response_fn_t cbfunc;
    pmix_setup_application_cbfunc_t setupcbfunc;
    pmix_lookup_cbfunc_t lkcbfunc;
    pmix_spawn_cbfunc_t spcbfunc;
    void *cbdata;
    /* an IOF pull registration waiting for the host's approval - retained,
     * so the approval can tell whether its slot still holds it */
    pmix_iof_req_t *iofreq;
} pmix_setup_caddy_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_setup_caddy_t);

typedef struct {
    pmix_list_item_t super;
    pmix_setup_caddy_t *cd;
} pmix_dmdx_remote_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_dmdx_remote_t);

typedef struct pmix_dmdx_local_t {
    pmix_list_item_t super;
    pmix_proc_t proc;     // id of proc whose data is being requested
    pmix_list_t loc_reqs; // list of pmix_dmdx_request_t elem is keeping track of
                          // all local ranks that are interested in this namespace-rank
    pmix_info_t *info;    // array of info structs for this request
    size_t ninfo;         // number of info structs
    bool requested;       // the host has already been asked for this target
    /* who is asking: requests are shared only by requesters of the same
     * uid, gid and job, since the server holding the data decides for
     * that identity - see docs/hosts/access-control.rst */
    uid_t uid;
    gid_t gid;
    pmix_nspace_t reqns;
    /* The host still owes an answer, but nobody waits for it: the last
     * requester's time ran out, or it disconnected. It stays in that
     * process's ngets - this is that process, retained - until the answer
     * comes, the host deregisters the process, or another request joins */
    pmix_rank_info_t *holder;
    size_t nbytes;        // size of info, in the holder's nbytes with it
    /* On local_reqs, and in local_index: next is the next one there for the
     * same target. Set by track_get() in pmix_server_get.c alone */
    bool tracked;
    struct pmix_dmdx_local_t *next;
} pmix_dmdx_local_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_dmdx_local_t);

typedef struct {
    pmix_list_item_t super;
    pmix_event_t ev;
    bool event_active;
    pmix_dmdx_local_t *lcd;
    /* the requester, retained: this is in its rank's ngets */
    pmix_peer_t *peer;
    char *key;
    /* the PMIX_DATA_SCOPE this requester gave, or PMIX_SCOPE_UNDEF. A
     * parked request is answered with it - not with the scope of the data
     * whose arrival woke it, which says nothing about what was asked */
    pmix_scope_t scope;
    pmix_modex_cbfunc_t cbfunc; // cbfunc to be executed when data is available
    void *cbdata;
    size_t nbytes;            // what the requester sent, in its rank's nbytes
} pmix_dmdx_request_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_dmdx_request_t);

/* event/error registration book keeping */
typedef struct {
    pmix_list_item_t super;
    pmix_peer_t *peer;
    bool enviro_events;
    /* identifies the registration message that added this entry - a
     * peer may hold several entries for one code, and a registration
     * the host refuses removes only its own */
    uint64_t regid;
} pmix_peer_events_info_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_peer_events_info_t);

typedef struct {
    pmix_list_item_t super;
    pmix_list_t peers; // list of pmix_peer_events_info_t
    int code;
    /* number of registrations the server itself has made for this
     * code - registrations by local clients are counted by "peers" */
    size_t nmine;
    /* true if we have asked our host to forward this code to us */
    bool active;
} pmix_regevents_info_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_regevents_info_t);

/* output held for a tool or client that has yet to ask for it. Releasing
 * one takes it out of its job's account - see pmix_server_iof.c */
typedef struct pmix_iof_cache_t {
    pmix_list_item_t super;
    pmix_proc_t source;
    pmix_iof_channel_t channel;
    pmix_byte_object_t *bo;
    pmix_info_t *info;
    size_t ninfo;
    size_t size;                    // the memory it holds
    struct pmix_iof_job_t *job;     // the account it is in, or NULL
    struct pmix_iof_cache_t *older; // the same job's, before and after it
    struct pmix_iof_cache_t *newer;
} pmix_iof_cache_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_iof_cache_t);

typedef struct {
    pmix_list_item_t super;
    char *name;
    pmix_proc_t *members;
    size_t nmembers;
} pmix_pset_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pset_t);

/* A namespace has ended: take its procs out of the process sets we hold, and
 * drop a set that has no members left. Progress thread only. */
void pmix_server_pset_purge(const char *nspace);

typedef struct {
    bool module_set;    // pmix_host_server has been set
    pmix_list_t nspaces;          // list of pmix_nspace_t for the nspaces we know about
    pmix_pointer_array_t clients; // array of pmix_peer_t local clients
    /* array of synthetic pmix_peer_t objects created solely to carry the
     * bfrops module of a foreign nspace we have been asked to pack data
     * for. These are NOT local clients: they have no rank_info, no socket
     * and no process behind them, so they are kept out of the clients
     * array - everything that walks that array (monitoring, cleanup
     * targeting, tool identity checks, peer lookup) reads peer->info as a
     * matter of course. See _findpeer() in src/common/pmix_data.c */
    pmix_pointer_array_t peer_cache;
    pmix_list_t collectives;      // list of active pmix_server_trkr_t
    pmix_list_t remote_pnd; // list of pmix_dmdx_remote_t awaiting arrival of data fror servicing
                            // remote req's
    pmix_list_t local_reqs;     // list of pmix_dmdx_local_t awaiting arrival of data from local neighbours
    pmix_hash_table_t local_index; // the first of those for each target, by its pmix_proc_t
    pmix_list_t gdata;  // cache of data given to me for passing to all clients
    pmix_list_t events; // list of pmix_regevents_info_t registered events
    pmix_list_t iof;    // IO to be forwarded to clients
    pmix_list_t iof_residuals;  // leftover bytes waiting for newline
    pmix_list_t psets;  // list of known psets and memberships
    pmix_list_t sessions; // pmix_server_session_t: the sessions the host registered
    size_t max_iof_cache; // max number of IOF messages to cache
    size_t max_iof_cache_bytes; // memory they may hold, a quarter of it for any one job [0 = no limit]
    int iof_ended_hold;         // seconds the output of a job that ended is kept
    size_t count_limit;         // PMIX_COUNT_LIMIT, except in a test
    size_t get_limit;           // PMIX_GET_LIMIT, except in a test
    size_t byte_limit;          // PMIX_BYTE_LIMIT, except in a test
    size_t max_event_regs_per_peer; // event registration entries one peer may hold [0 = no limit]
    size_t max_iof_reqs_per_peer;   // IOF pull requests one peer may hold [0 = no limit]
    size_t max_invites_per_peer;    // unresolved invitations one peer may lead [0 = no limit]
    size_t max_modex_marks;         // participant-set modex marks one rank keeps [0 = no limit]
    bool tool_connections_allowed;
    char *tmpdir;             // temporary directory for this server
    char *system_tmpdir;      // system tmpdir
    bool system_tmpdir_given; // the host named it, rather than it defaulting
    bool fence_localonly_opt; // local-only fence optimization
    pmix_list_t grp_collectives;  // group-op collectives
    /* pmix_proclist_t: the last jobs to end here, oldest first - see
     * pmix_server_nspace_has_ended() */
    pmix_list_t ended_nspaces;
    /* bumped each time a namespace's count of local procs grows - see
     * pmix_server_rank_added(). Only ever compared for order, so it never
     * needs resetting */
    uint32_t grow_epoch;
    pmix_pointer_array_t monitors;  // monitoring operations
    // verbosity for server get operations
    int get_output;
    int get_verbose;
    // verbosity for server connect operations
    int connect_output;
    int connect_verbose;
    // verbosity for server fence operations
    int fence_output;
    int fence_verbose;
    // verbosity for server pub operations
    int pub_output;
    int pub_verbose;
    // verbosity for server spawn operations
    int spawn_output;
    int spawn_verbose;
    // verbosity for server event operations
    int event_output;
    int event_verbose;
    // verbosity for server iof operations
    int iof_output;
    int iof_verbose;
    // verbosity for basic server functions
    int base_output;
    int base_verbose;
    // verbosity for server group operations
    int group_output;
    int group_verbose;
} pmix_server_globals_t;

/* Build the switchyard's per-command caddy. A failed allocation leaves
 * (c) NULL and takes no reference: this used to write through the NULL
 * on the very next line, so one allocation failure killed the server and
 * every client it was hosting. Every dispatch arm tests (c) and answers
 * the requester PMIX_ERR_NOMEM instead. */
#define PMIX_GDS_CADDY(c, p, t)                  \
    do {                                         \
        (c) = PMIX_NEW(pmix_server_caddy_t);     \
        if (PMIX_LIKELY(NULL != (c))) {          \
            (c)->hdr.tag = (t);                  \
            PMIX_RETAIN((p));                    \
            (c)->peer = (p);                     \
        } else {                                 \
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);      \
        }                                        \
    } while (0)

/* The caddy carries the tracker across an async hop onto the progress
 * thread, so it takes a reference for the duration - anything else that
 * runs in between (a departing participant completing the collective, for
 * one) would otherwise release the tracker out from under the handler.
 * The caddy's destructor gives the reference back. Note the reference
 * keeps the object alive; it does NOT keep it on the collectives list, so
 * a handler must still check that it is there before acting on it. */
/* Both macros tolerate the allocation failing: the caddy pointer is left
 * NULL and the tracker keeps the reference it had. Writing (c)->trk
 * unconditionally was a NULL dereference on the progress thread - the
 * collectives sweep in pmix_server_registration.c is the only user, and
 * it runs while holding no lock it could release. The collective does
 * not get driven in that case, which is a hang rather than a crash;
 * callers that can do better should test (c). */
#define PMIX_SETUP_COLLECTIVE(c, t)        \
    do {                                   \
        (c) = PMIX_NEW(pmix_trkr_caddy_t); \
        if (NULL != (c)) {                 \
            PMIX_RETAIN((t));              \
            (c)->trk = (t);                \
        }                                  \
    } while (0)

#define PMIX_EXECUTE_COLLECTIVE(c, t, f)                                                \
    do {                                                                                \
        PMIX_SETUP_COLLECTIVE(c, t);                                                    \
        if (NULL != (c)) {                                                              \
            pmix_event_assign(&((c)->ev), pmix_globals.evbase, -1, EV_WRITE, (f), (c)); \
            pmix_event_active(&((c)->ev), EV_WRITE, 1);                                 \
        }                                                                               \
    } while (0)

PMIX_EXPORT void pmix_pending_nspace_requests(pmix_namespace_t *nptr);
/* Answer the requests parked for this rank (or, for a NULL lcd, for any
 * rank) now that its data may be here. Each is answered with the scope its
 * own requester gave - see pmix_dmdx_request_t.scope. */
PMIX_EXPORT pmix_status_t pmix_pending_resolve(pmix_namespace_t *nptr, pmix_rank_t rank,
                                               pmix_status_t status,
                                               pmix_dmdx_local_t *lcd);

/* Fail every requester parked on this direct-modex tracker with the given
 * status, then unlink and release the tracker. Each parked request holds
 * its own reference on the tracker and owns the server caddy of the client
 * waiting behind it, so a caller that simply releases the tracker leaks
 * both and leaves those clients waiting forever. */
/* Answer the gets that a peer was waiting on when it disconnected or, if
 * proc is given, those of a process or namespace the host deregisters. What
 * the host has yet to answer stays on local_reqs, counted for the process,
 * only in the first case */
PMIX_EXPORT void pmix_server_drop_gets(pmix_peer_t *peer, const pmix_proc_t *proc,
                                       pmix_status_t status);

/* The two halves of the account of cached output: take an entry that is
 * being released out of it, and note that a job has ended, so that what is
 * left of its output goes after pmix_server_globals.iof_ended_hold */
PMIX_EXPORT void pmix_server_iof_uncache(pmix_iof_cache_t *iof);
PMIX_EXPORT void pmix_server_iof_job_ended(const char *nspace);

PMIX_EXPORT void pmix_server_fail_local_reqs(pmix_dmdx_local_t *lcd,
                                             pmix_status_t status);

/* The mirror of the above for the other deferral list. remote_pnd holds
 * the host's own PMIx_server_dmodex_request calls, parked until the
 * local client they name commits its data - and committing is the only
 * thing that ever takes one off the list again. When that client departs
 * instead, answer the host with a status: it is holding a request on
 * behalf of a remote server whose client is blocked in PMIx_Get, and
 * nothing else will ever tell it otherwise. Matches on either the
 * departing peer or a proc (whose rank may be PMIX_RANK_WILDCARD for a
 * whole namespace), exactly as pmix_server_purge_events does. */
PMIX_EXPORT void pmix_server_fail_remote_pnd(pmix_peer_t *peer,
                                             pmix_proc_t *proc,
                                             pmix_status_t status);

/* Answer one parked request with a status, unlink it and release it. */
PMIX_EXPORT void pmix_server_fail_remote_req(pmix_dmdx_remote_t *dcd,
                                             pmix_status_t status);

/* Answer every request still parked on remote_pnd. Both roles that own
 * the list owe this at teardown for the same reason the local_reqs drain
 * above is owed: a bare PMIX_LIST_DESTRUCT frees the caddies without ever
 * calling the pmix_dmodex_response_fn_t the host supplied, so the host is
 * left holding a request it will never hear about again. */
PMIX_EXPORT void pmix_server_drain_remote_pnd(pmix_status_t status);

/* Answer a direct-modex request for one rank of a job we host, honoring a
 * PMIX_REQUIRED_KEY in its directives. On return, *wait says the key is not
 * here yet and the request must stay parked. See pmix_server_dmodex.c. */
PMIX_EXPORT pmix_status_t pmix_server_dmodex_answer(const pmix_proc_t *proc,
                                                    const pmix_info_t *info, size_t ninfo,
                                                    char **data, size_t *sz, bool *wait);

/* Will this rank of ours post nothing more: was its process lost, or has it
 * finalized and not initialized again? See pmix_server_dmodex.c. */
bool pmix_server_rank_is_done(const pmix_rank_info_t *info);

PMIX_EXPORT pmix_status_t pmix_server_abort(pmix_peer_t *peer, pmix_buffer_t *buf,
                                            pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_commit(pmix_peer_t *peer, pmix_buffer_t *buf);

PMIX_EXPORT pmix_status_t pmix_server_fence(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                            pmix_modex_cbfunc_t modexcbfunc);

PMIX_EXPORT pmix_status_t pmix_server_get(pmix_buffer_t *buf, pmix_modex_cbfunc_t cbfunc,
                                          void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_publish(pmix_peer_t *peer, pmix_buffer_t *buf,
                                              pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_lookup(pmix_peer_t *peer, pmix_buffer_t *buf,
                                             pmix_lookup_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_unpublish(pmix_peer_t *peer, pmix_buffer_t *buf,
                                                pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_spawn(pmix_peer_t *peer, pmix_buffer_t *buf,
                                            pmix_spawn_cbfunc_t cbfunc, void *cbdata);
/* Parse a spawn request's output-forwarding directives. On return,
 * *inherit is true when nothing in the request decided which channels to
 * forward, which is the caller's signal to give the child job its
 * parent's settings on every channel; otherwise *channels holds those the
 * request named true - see pmix_server_process_iof(). */
PMIX_EXPORT void pmix_server_spawn_parser(pmix_peer_t *peer,
                                          pmix_iof_channel_t *channels,
                                          pmix_iof_flags_t *flags,
                                          bool *inherit,
                                          pmix_info_t *info,
                                          size_t ninfo);
/* A spawn request that named any output channel is taken exactly as
 * written - see pmix_server_spawn_parser(). Replace what it named with all
 * three output channels as the parser resolved them ("channels"), so the
 * host can register them with the job for every server its output
 * reaches. A request that named none is left as it is */
PMIX_EXPORT pmix_status_t pmix_server_state_channels(pmix_iof_channel_t channels,
                                                     pmix_info_t **info, size_t *ninfo);
PMIX_EXPORT pmix_status_t pmix_server_process_iof(pmix_setup_caddy_t *cd,
                                                  char nspace[]);

PMIX_EXPORT void pmix_server_spcbfunc(pmix_status_t status, char nspace[], void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_connect(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                              pmix_op_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_disconnect(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                                 pmix_op_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_notify_error(pmix_status_t status, pmix_proc_t procs[],
                                                   size_t nprocs, pmix_proc_t error_procs[],
                                                   size_t error_nprocs, pmix_info_t info[],
                                                   size_t ninfo, pmix_op_cbfunc_t cbfunc,
                                                   void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_register_events(pmix_peer_t *peer, pmix_buffer_t *buf,
                                                      pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT void pmix_server_deregister_events(pmix_peer_t *peer, pmix_buffer_t *buf);

/* True if the peer's pid is the one the kernel reported for its
 * connection - the local transport, on a platform that reports one - and
 * then *pid holds it. Over TCP the pid on record is only what the peer's
 * library sent, and the answer is false. */
PMIX_EXPORT bool pmix_server_verified_pid(const pmix_peer_t *peer, pid_t *pid);

/* True for the keys that say who made a request - PMIX_USERID,
 * PMIX_GRPID, PMIX_REQUESTOR_PID, PMIX_REQUESTED_GRPID */
PMIX_EXPORT bool pmix_server_is_identity_key(const char *key);

/* True for the four keys pmix_server_add_requester_id stamps: PMIX_USERID,
 * PMIX_GRPID, PMIX_REQUESTOR_PID and PMIX_REQUESTED_GRPID. Once it has
 * run, every entry carrying one of them is one it added */
PMIX_EXPORT bool pmix_server_is_stamped_key(const char *key);

/* True if a request from this peer may carry the identity of the process
 * that first made it, relayed by the peer: the peer runs as root or as
 * this server's own user, by the uid its connection established, whatever
 * kind of process it is. Such a peer can already act as this server can.
 * See pmix_server_add_requester_id. */
PMIX_EXPORT bool pmix_server_peer_may_relay(const pmix_peer_t *peer);

/* True if a request carrying this array from this peer carries the
 * identity of the process that made it, relayed: the peer may relay
 * (pmix_server_peer_may_relay) and the array holds both a PMIX_USERID and a
 * PMIX_GRPID. Judge it before the array is stamped. */
PMIX_EXPORT bool pmix_server_request_relayed(const pmix_peer_t *peer, const pmix_info_t *info,
                                             size_t ninfo);

/* Mark an array about to be passed up to the host with the identity of
 * the process that made the request. The host authorizes on these; see
 * docs/hosts/authorization.rst.
 *  - PMIX_USERID and PMIX_GRPID are identity, never anything else. For a
 *    relayed request (pmix_server_request_relayed) they are the ones it
 *    carries - numbers, stamped by the server the requesting process
 *    connected to and passed on unchanged by every server since - and so
 *    is a PMIX_REQUESTOR_PID it carries, which must be a pid above zero.
 *    For any other, they are the uid and gid recorded for the peer at
 *    connection, and PMIX_REQUESTOR_PID the pid the kernel reported for
 *    its connection - added only when there is one (the local transport,
 *    on a platform that reports it), never over TCP, where the pid on
 *    record is only what the peer's library sent. Anything the requester
 *    supplied for them is dropped.
 *  - PMIX_REQUESTED_GRPID is the group the request asks to have the work
 *    charged to, if it names one, by number or by name - always passed on
 *    as a uint32, from any requester. The host decides whether to accept
 *    it.
 * The array is refused (PMIX_ERR_BAD_PARAM) if it carries any of these
 * keys more than once, so the host and any check can never read
 * different copies, or a relayed identity that is not numbers. A
 * requested group that cannot be resolved is refused too
 * (PMIX_ERR_NOT_FOUND for an unknown name, PMIX_ERR_BAD_PARAM for a value
 * of the wrong type). On a refusal the array is left as it was.
 * The stamped entries are appended at the end of the array. The array is
 * replaced by a new one - *info and *ninfo are updated, and the old array
 * is released - so the caller must own it. A NULL/zero array is fine and
 * comes back holding just the stamped entries. */
PMIX_EXPORT pmix_status_t pmix_server_add_requester_id(pmix_peer_t *peer, pmix_info_t **info,
                                                       size_t *ninfo);

/* The same, for a publish: only PMIX_USERID and PMIX_GRPID are added, and a
 * requested group the publisher named is dropped rather than passed on. A
 * publish's info is the data being published, and a host stores every key
 * it does not recognize as part of it - so anything more the library adds
 * becomes a published key of its own, which the publisher's next publish
 * then collides with */
PMIX_EXPORT pmix_status_t pmix_server_add_requester_publisher(pmix_peer_t *peer,
                                                              pmix_info_t **info, size_t *ninfo);

/* Mark a spawn request about to be passed up to the host with what kind of
 * process made it: exactly one PMIX_REQUESTOR_IS_TOOL and one
 * PMIX_REQUESTOR_IS_CLIENT, both booleans, as the Standard requires of the
 * spawn upcall. They come from the peer's type recorded at connection; a
 * tool that took a job's identity from its environment is both. For a
 * relayed request - "relayed", as pmix_server_request_relayed said before
 * the identity was stamped - they are the pair it carries, given both,
 * which must be booleans; two of either is refused (PMIX_ERR_BAD_PARAM).
 * Otherwise any the requester supplied about itself are dropped. The pair
 * is appended and the array replaced, exactly as
 * pmix_server_add_requester_id does. */
PMIX_EXPORT pmix_status_t pmix_server_add_requester_type(pmix_peer_t *peer, pmix_info_t **info,
                                                         size_t *ninfo, bool relayed);

/* Access to a namespace by user and group - see
 * docs/hosts/access-control.rst and pmix_server_access.c.
 *
 * A host applies the same rule to what it does for clients and tools by
 * keeping its own copies - a pmix_access_t for each job, built with
 * pmix_server_access_load() from the info it registers the job with, and a
 * pmix_user_t for each requester - and calling pmix_server_access_check()
 * with them from its own thread. Those functions, and the pmix_user_t and
 * pmix_access_t helpers, touch nothing but their arguments; everything
 * else here runs on the progress thread. PMIX_CAP_ACCESS_CHECK says they
 * exist. */

/* A user, and every group it belongs to - primary and supplementary */
typedef struct {
    pmix_list_item_t super;
    uid_t uid;
    gid_t *gids;
    uint16_t ngids;
} pmix_user_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_user_t);

/* A new user record for uid, belonging to no groups yet */
PMIX_EXPORT pmix_user_t *pmix_server_user_create(uid_t uid);

/* Look the user's groups up, with getpwuid_r and getgrouplist - for a host
 * that keeps its own records and looks the groups up on its own thread.
 * The library itself never calls it. A user with no account belongs to
 * none. A lookup that fails keeps the groups the record had, and returns
 * PMIX_ERR_UNREACH; a buffer too small is retried with a larger one */
PMIX_EXPORT pmix_status_t pmix_server_user_refresh(pmix_user_t *user);

/* The rule: may requester access job? PMIX_SUCCESS for root, the user
 * this process runs as, the job's owner (our own user when it has none),
 * a user its access list names, or a member of a group it names, as the
 * requester's record lists its groups - else PMIX_ERR_NO_PERMISSIONS.
 * Nothing is looked up. */
PMIX_EXPORT pmix_status_t pmix_server_access_check(pmix_user_t *requester,
                                                   const pmix_access_t *job);

/* A job's owner and access list for a host's own copy: construct it,
 * load it from the info the job is registered with (PMIX_USERID,
 * PMIX_GRPID, PMIX_ACCESS_PERMISSIONS or its PMIX_ACCESS_USERIDS /
 * PMIX_ACCESS_GRPIDS, at the top level or in a PMIX_JOB_INFO_ARRAY; names
 * are resolved), and destruct it. A malformed access list returns
 * PMIX_ERR_BAD_PARAM and changes nothing; a list the info does not name
 * is kept as it was. */
PMIX_EXPORT void pmix_server_access_construct(pmix_access_t *acc);
PMIX_EXPORT pmix_status_t pmix_server_access_load(pmix_access_t *acc, const pmix_info_t *info,
                                                  size_t ninfo);
PMIX_EXPORT void pmix_server_access_destruct(pmix_access_t *acc);

/* The server's user records: the groups the host says a user belongs to,
 * from PMIX_USER_GRPIDS - with PMIX_USERID in
 * PMIx_server_register_resources, or for the job's owner in
 * PMIx_server_register_nspace. The library never looks a user's groups up
 * itself. pmix_server_user_register() replaces the record's groups with
 * the host's; a user the host gave no groups for has no record, and is
 * judged by the one group its request is made under (see
 * pmix_server_access_permitted). Root and our own user, who need no
 * groups, are never recorded. Records are kept until the host deregisters
 * the user - pmix_server_user_remove(), on
 * PMIx_server_deregister_resources naming the PMIX_USERID - or the server
 * finalizes. */
PMIX_EXPORT pmix_status_t pmix_server_user_register(uid_t uid, const gid_t *gids, size_t ngids);

/* The groups a PMIX_USER_GRPIDS names: a data array of them (or one group),
 * each a number or a name. *gids is allocated; the caller frees it */
PMIX_EXPORT pmix_status_t pmix_server_gids_from_value(const pmix_value_t *val, gid_t **gids,
                                                      size_t *ngids);
PMIX_EXPORT pmix_user_t *pmix_server_user_find(uid_t uid);

/* The groups to do work as uid with - in a child that drops to it, see
 * pmix_util_run_as(): those the host registered for the user, else gid
 * alone. *gids is allocated; the caller frees it. Read from the record,
 * so no lookup is made */
PMIX_EXPORT pmix_status_t pmix_server_user_groups(uid_t uid, gid_t gid, gid_t **gids,
                                                  size_t *ngids);
PMIX_EXPORT void pmix_server_user_remove(uid_t uid);

/* pmix_server_access_check for nptr: with the groups the host registered
 * for uid if it did, else with gid - the group the request is made under,
 * (gid_t) -1 for none - alone */
PMIX_EXPORT bool pmix_server_access_permitted(uid_t uid, gid_t gid, const pmix_namespace_t *nptr);

/* the same for a connected peer, by the identity it connected with - and
 * a job's own processes, and anyone reading the server's own namespace,
 * are always allowed. A peer on the local socket is judged by its
 * process's groups (pmix_server_process_groups) */
PMIX_EXPORT bool pmix_server_peer_permitted(const pmix_peer_t *peer, const pmix_namespace_t *nptr);

/* The groups of a process connected on the local socket, taken from, in
 * order: the list the kernel reported for it when it connected
 * (kg->gids); the groups the host registered for uid; egid, its
 * effective gid as the kernel reported it, alone. *gids points into kg,
 * the user's record, or egid - nothing is allocated */
PMIX_EXPORT void pmix_server_process_groups(const pmix_kernel_groups_t *kg, uid_t uid,
                                            const gid_t *egid, const gid_t **gids,
                                            size_t *ngids);

/* Whether gid is one of the groups pmix_server_process_groups gives */
PMIX_EXPORT bool pmix_server_process_in_group(const pmix_kernel_groups_t *kg, uid_t uid,
                                              gid_t egid, gid_t gid);

/* For data this server answers itself: as pmix_server_peer_permitted, but a
 * namespace the host never registered with us (see pmix_access_t.registered)
 * is not ours to judge, and is allowed - its data comes from the host */
PMIX_EXPORT bool pmix_server_peer_may_access(const pmix_peer_t *peer,
                                             const pmix_namespace_t *nptr);

/* the same, by namespace name - an empty or unknown name is allowed, since
 * it names no job this server holds */
PMIX_EXPORT bool pmix_server_peer_may_access_nspace(const pmix_peer_t *peer, const char *nspace);

/* Events - see docs/how-things-work/event_notification.rst. An event reaches a
 * process only if the user who raised it may access that process's job.
 *
 * Who raised it is what its PMIX_USERID says. The server stamps a local
 * client's or tool's event with the user its connection gives, and that
 * stamp travels with the event when the host relays it to other nodes.
 * An event that reaches the server with no PMIX_USERID - one the host or
 * this server raised - is stamped with the server's own user and group
 * when it is accepted, so every event the server delivers names its
 * raiser. pmix_server_event_raiser() reads the stamp: *found is false
 * when there is no PMIX_USERID, and *gid is (gid_t) -1 when there is no
 * PMIX_GRPID. A PMIX_USERID or PMIX_GRPID that is not a number, or given
 * twice, is PMIX_ERR_BAD_PARAM. */
PMIX_EXPORT pmix_status_t pmix_server_event_raiser(const pmix_info_t *info, size_t ninfo,
                                                   bool *found, uid_t *uid, gid_t *gid);

/* May the event cd reach recipient? Never for one that names no raiser;
 * always for one our own user, root or the recipient's own job raised;
 * otherwise the rule
 * (pmix_server_access_check) for the recipient's job - with the raiser's
 * groups from cd->raiser_gids when it was raised on this node, else as
 * pmix_server_access_permitted with the stamped PMIX_GRPID */
PMIX_EXPORT bool pmix_server_event_may_reach(const pmix_notify_caddy_t *cd,
                                             const pmix_peer_t *recipient);

/* A copy of the groups of a connected raiser, as
 * pmix_server_process_groups gives them, for cd->raiser_gids. *gids is
 * allocated; the caller frees it */
PMIX_EXPORT pmix_status_t pmix_server_event_raiser_groups(const pmix_peer_t *raiser,
                                                          gid_t **gids, size_t *ngids);

/* What a host registration gives for a job's owner and access list -
 * PMIX_USERID, PMIX_GRPID and PMIX_ACCESS_PERMISSIONS (or its
 * PMIX_ACCESS_USERIDS / PMIX_ACCESS_GRPIDS), at the top level or inside a
 * PMIX_JOB_INFO_ARRAY - read and checked, not yet applied */
typedef struct {
    pmix_access_t acc;  // the owner, and the lists given (held here)
    bool empty;         // the registration gave nothing
    bool uids_given, gids_given, gid_given;
} pmix_access_change_t;

/* Read and check what a registration gives for nptr - NULL for a job not
 * yet created - changing nothing but chg. An owner id that is not a number
 * is ignored, as it always has been; a malformed access list returns
 * PMIX_ERR_BAD_PARAM. So does an owner that is not the user and group of
 * every process nptr already holds, with *misfit (if given) the first such
 * process and named->uid / named->gid (if given) the owner named,
 * named->gid (gid_t) -1 for a group not given. On success chg holds the
 * change: apply it, or free it */
PMIX_EXPORT pmix_status_t pmix_server_access_prepare(const pmix_namespace_t *nptr,
                                                     const pmix_info_t *info, size_t ninfo,
                                                     pmix_access_change_t *chg,
                                                     pmix_rank_info_t **misfit,
                                                     pmix_access_t *named);
/* Apply a checked change to nptr. It cannot fail, and frees chg */
PMIX_EXPORT void pmix_server_access_apply(pmix_namespace_t *nptr, pmix_access_change_t *chg);
/* Free a checked change that is not applied */
PMIX_EXPORT void pmix_server_access_change_free(pmix_access_change_t *chg);

/* Set nptr's owner from a source of the given strength - only a stronger
 * source replaces the user (see pmix_owner_source_t), and the group is
 * taken from the first source that gives one (owner_gid_known) */
PMIX_EXPORT void pmix_server_access_set_owner(pmix_namespace_t *nptr, uid_t uid, gid_t gid,
                                              pmix_owner_source_t source);

/* May a process of this uid and gid be one of nptr's? Every process of a
 * job is its owner's user and group, as far as the owner is known yet */
PMIX_EXPORT bool pmix_server_access_owner_fits(const pmix_namespace_t *nptr, uid_t uid,
                                               gid_t gid);

/* Data held on another node - see docs/hosts/access-control.rst. A job not
 * registered here whose data we fetched from the server holding it records
 * the requester identities that server approved (pmix_access_t apv_*) */
PMIX_EXPORT pmix_status_t pmix_server_access_approve(pmix_namespace_t *nptr, uid_t uid, gid_t gid);

/* May the peer be answered from what we hold for nptr? For a registered job,
 * pmix_server_peer_permitted. For one we only hold a copy of, the job's own
 * processes, root, our own user, and the identities its holder approved -
 * anyone else must be asked about by the holder */
PMIX_EXPORT bool pmix_server_peer_may_use_copy(const pmix_peer_t *peer,
                                               const pmix_namespace_t *nptr);

/* the same, by namespace name - a name we hold nothing for is allowed,
 * since there is nothing here to answer from */
PMIX_EXPORT bool pmix_server_peer_may_use_copy_nspace(const pmix_peer_t *peer, const char *nspace);

/* The holder's check for a remote requester, named in a direct-modex
 * request by PMIX_USERID, PMIX_GRPID and PMIX_REQUESTOR: success when no
 * requester is named (the host asking for itself), for the job's own
 * processes, or when the rule allows; else PMIX_ERR_NO_PERMISSIONS */
PMIX_EXPORT pmix_status_t pmix_server_access_check_remote(const pmix_namespace_t *nptr,
                                                          const pmix_info_t *info, size_t ninfo);

/* Name the requester on directives going to our host for a direct modex:
 * any PMIX_REQUESTOR, and any of the identity keys
 * (pmix_server_is_identity_key) already there, is dropped, and the peer's
 * connection uid and gid, its kernel-reported pid where there is one
 * (pmix_server_verified_pid), and its process ID are added. The array is
 * replaced; the old one freed */
PMIX_EXPORT pmix_status_t pmix_server_access_identify(const pmix_peer_t *peer, pmix_info_t **info,
                                                      size_t *ninfo);

/* the connected client or tool that proc is, or NULL */
PMIX_EXPORT pmix_peer_t *pmix_server_access_find_peer(const pmix_proc_t *proc);

/* Who a request acting on processes is for.
 *   - a connected client or tool: *peer is it, *uid and *gid its user
 *     and group;
 *   - a request the host relays for a user (its directives carry
 *     PMIX_USERID): *uid is that user, and *gid the PMIX_GRPID with it, or
 *     (gid_t) -1;
 *   - otherwise the host's own: *host is set and *uid, *gid are our own.
 * A request marked as relayed (PMIX_MONITOR_PROXY) that does not say for
 * whom is refused with PMIX_ERR_NO_PERMISSIONS - it would otherwise pass
 * as the host's own, which is not restricted. */
PMIX_EXPORT pmix_status_t pmix_server_access_requester(const pmix_proc_t *requestor,
                                                       const pmix_info_t *directives,
                                                       size_t ndirs, pmix_peer_t **peer,
                                                       bool *host, uid_t *uid, gid_t *gid);

/* May that requester act on this job? The host may act on any */
PMIX_EXPORT bool pmix_server_access_requester_may(pmix_peer_t *peer, bool host, uid_t uid,
                                                  gid_t gid, pmix_namespace_t *nptr);

/* A session the host registered (PMIx_server_register_session), and who
 * may read it. It is kept here rather than in a datastore because more
 * than one of those can hold the session's values. A session known only
 * from the registration of a job in it has no entry */
typedef struct {
    pmix_list_item_t super;
    uint32_t sid;
    pmix_access_t access;
} pmix_server_session_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_server_session_t);

/* Read and check the owner and access list a session registration gives,
 * as pmix_server_access_prepare does a job's, changing nothing but chg */
PMIX_EXPORT pmix_status_t pmix_server_session_prepare(uint32_t sid, const pmix_info_t *info,
                                                      size_t ninfo, pmix_access_change_t *chg);
/* Record the session with that change, creating its entry if it has none.
 * Always takes chg */
PMIX_EXPORT pmix_status_t pmix_server_session_apply(uint32_t sid, pmix_access_change_t *chg);
PMIX_EXPORT void pmix_server_session_remove(uint32_t sid);

/* May the peer read this session's values, having named it by its ID? Yes
 * for root, our own user, the session's owner, a user or group on its
 * access list, and a peer that may access a job registered here in that
 * session */
PMIX_EXPORT bool pmix_server_peer_may_read_session(const pmix_peer_t *peer, uint32_t sid);

/* release the server's user records */
PMIX_EXPORT void pmix_server_access_finalize(void);

/* A PMIX_USERID or PMIX_GRPID - and each entry of a PMIX_ACCESS_USERIDS or
 * PMIX_ACCESS_GRPIDS list - may be given as a name, and is resolved to its
 * number where it enters the library, so that only the number is used from
 * there on - internally and with the host. For an array passed in that is
 * not ours to change: if it (or an info array nested in it) gives any of
 * them by name, *out is a copy with the names resolved, which the
 * caller releases with PMIx_Info_free(*out, *nout); otherwise *out is NULL
 * and the array can be used as it is. A name that does not resolve returns
 * PMIX_ERR_NOT_FOUND. */
PMIX_EXPORT pmix_status_t pmix_server_normalize_ids(const pmix_info_t *info, size_t ninfo,
                                                    pmix_info_t **out, size_t *nout);

/* For an up-call that has no process argument (iof_pull, register_events):
 * name the requesting peer in the array with PMIX_REQUESTOR, in place of
 * any the requester supplied. Replaces the array exactly as
 * pmix_server_add_requester_id does. */
PMIX_EXPORT pmix_status_t pmix_server_add_requester_proc(pmix_peer_t *peer, pmix_info_t **info,
                                                         size_t *ninfo);

/* Is this a key a participant in a collective may not give? The up-call is
 * made for all of the participants, so it names no requester
 * (pmix_server_is_identity_key), and PMIX_LOCAL_COLLECTIVE_STATUS is this
 * server's to say: it finds its own entry again by that key */
PMIX_EXPORT bool pmix_server_is_collective_key(const char *key);

/* Remove any such entry among the first nfrom entries of info - the ones a
 * participant in a fence, connect or disconnect sent - and move the entries
 * after them, through ninfo, down to close the gap. The slots freed at the
 * end are left empty. Returns how many were removed, which the caller takes
 * off both its counts. */
PMIX_EXPORT size_t pmix_server_strip_collective_keys(pmix_info_t *info, size_t nfrom,
                                                     size_t ninfo);

PMIX_EXPORT pmix_status_t pmix_server_query(pmix_peer_t *peer, pmix_buffer_t *buf,
                                            pmix_info_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_log(pmix_peer_t *peer, pmix_buffer_t *buf,
                                          pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_alloc(pmix_peer_t *peer, pmix_buffer_t *buf,
                                            pmix_info_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_job_ctrl(pmix_peer_t *peer, pmix_buffer_t *buf,
                                               pmix_info_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_monitor(pmix_peer_t *peer, pmix_buffer_t *buf,
                                              pmix_info_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_get_credential(pmix_peer_t *peer, pmix_buffer_t *buf,
                                                     pmix_credential_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_validate_credential(pmix_peer_t *peer, pmix_buffer_t *buf,
                                                          pmix_validation_cbfunc_t cbfunc,
                                                          void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_iofreg(pmix_peer_t *peer, pmix_buffer_t *buf,
                                             pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_iofstdin(pmix_peer_t *peer, pmix_buffer_t *buf,
                                               pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_iofdereg(pmix_peer_t *peer, pmix_buffer_t *buf,
                                               pmix_op_cbfunc_t cbfunc, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_group(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                            pmix_group_operation_t op);
PMIX_EXPORT pmix_status_t pmix_server_group_join(pmix_server_caddy_t *cd,
                                                 pmix_buffer_t *buf,
                                                 pmix_op_cbfunc_t cbfunc);
PMIX_EXPORT pmix_status_t pmix_server_group_invite(pmix_server_caddy_t *cd,
                                                   pmix_buffer_t *buf,
                                                   pmix_op_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_event_recvd_from_client(pmix_peer_t *peer, pmix_buffer_t *buf,
                                                              pmix_op_cbfunc_t cbfunc,
                                                              void *cbdata);
PMIX_EXPORT void pmix_server_execute_collective(int sd, short args, void *cbdata);

/* Fail a collective that can no longer be completed: answer every local
 * participant with the given status, then unlink and release the tracker.
 * Every arm that abandons a tracker owes this - a tracker simply released
 * hangs each participant parked on it, since the caddy destructor sends
 * nothing. Implemented in pmix_server_registration.c beside
 * pmix_server_execute_collective; also used by pmix_server_trk_peer_lost. */
PMIX_EXPORT void pmix_server_fail_collective(pmix_server_trkr_t *trk,
                                             pmix_status_t status);

PMIX_EXPORT pmix_status_t pmix_server_initialize(void);

/* Generic completion callback used by the blocking form of the public
 * server APIs: it records the status where the waiting caller can read
 * it and wakes the caller's lock. The cbdata must be a pmix_lock_t. */
PMIX_EXPORT void pmix_server_lock_opcbfunc(pmix_status_t status, void *cbdata);

PMIX_EXPORT void pmix_server_message_handler(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                                             pmix_buffer_t *buf, void *cbdata);

/* Deliver output from source on the given channel, as
 * PMIx_server_IOF_deliver does, but here and now: for code already on the
 * progress thread, which must not go through that entry point - it
 * thread-shifts, and refuses once PMIx_server_finalize has cleared
 * pmix_globals.initialized, which happens before finalize drains the
 * progress thread. Copies whatever it keeps, so the caller's bytes and
 * directives are its own again on return. Progress thread only */
/* The channels of its parent's output forwarding a job has: those its
 * spawn named true, or all of them when it named none and the host allows
 * it */
PMIX_EXPORT pmix_iof_channel_t pmix_server_iof_inherit_mask(const char *nspace);

/* At a job's registration, for output that this server writes: a job that
 * inherits the output forwarding of the one that spawned it is formatted
 * the same way, but for the directives of its own, and has the same output
 * files if it names none */
PMIX_EXPORT void pmix_server_iof_inherit(pmix_namespace_t *nptr);

PMIX_EXPORT pmix_status_t pmix_server_iof_deliver_local(const pmix_proc_t *source,
                                                        pmix_iof_channel_t channel,
                                                        const pmix_byte_object_t *bo,
                                                        const pmix_info_t info[], size_t ninfo);

/* Receive callback registered with the PTL for output forwarded to us
 * by our host or another server - see PMIx_server_init. */
PMIX_EXPORT void pmix_server_iof_handler(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                                         pmix_buffer_t *buf, void *cbdata);

/* Discard what a departed peer (or namespace) left behind: its event and
 * IOF registrations, cached notifications naming it, the group
 * invitations it leads, and the direct-modex trackers waiting on data it
 * will now never publish.
 *
 * "status" is what those waiters are told, and it is the caller's to say
 * because only the caller knows what happened.  A peer that FINALIZED took
 * its data with it and nothing was lost - the answer is that the key is not
 * there.  A peer whose connection dropped is the case LOST_CONNECTION
 * describes. */
PMIX_EXPORT void pmix_server_purge_events(pmix_peer_t *peer, pmix_proc_t *proc,
                                          pmix_status_t status);

/* Record that the server itself has registered for the given event
 * codes. Only system (environmental) codes are tracked as those are the
 * only ones we ask our host to forward. The codes our host is not
 * already forwarding are sorted to the front of the array - the array is
 * treated as an unordered set everywhere else, so the reordering is
 * harmless - and their number is returned. A return of zero means every
 * requested code is already being forwarded and the host need not be
 * called. */
PMIX_EXPORT size_t pmix_server_activate_events(pmix_status_t *codes, size_t ncodes);

/* Release a registration the server itself made for the given event
 * codes. Any code that is left without a registrant - neither the server
 * nor any local client - is dropped, and our host is told to stop
 * forwarding it. Also used to undo a pmix_server_activate_events call
 * whose host up-call was rejected. */
PMIX_EXPORT void pmix_server_deactivate_events(pmix_status_t *codes, size_t ncodes);

/* If no registrant remains for the code tracked by this object - neither
 * a local client nor the server itself - then remove it from the server's
 * event registration store, tell our host to stop forwarding the code if
 * we had asked it to start, and release it. Returns true if the object
 * was released. */
PMIX_EXPORT bool pmix_server_prune_reginfo(pmix_regevents_info_t *reginfo);

/* Handle the departure of a cleanly-finalized local client peer whose
 * socket has dropped: decrement the rank's live-process count and leave
 * the peer in place as an inert finalized "tombstone" at its existing
 * clients slot (info->peerid unchanged, slot not nulled), to be reclaimed
 * at the next reconnect for the rank or at namespace deregistration. Only
 * a stranded peer that a newer connection has already displaced
 * (info->peerid no longer names it) is freed here. Deferring the free and
 * never moving a live peerid keeps concurrent spawn/connect/disconnect
 * collectives and direct-modex gets - which resolve ranks through
 * info->peerid - from racing peer teardown. See
 * docs/how-things-work/init-finalize.rst. */
PMIX_EXPORT void pmix_server_peer_finalized(pmix_peer_t *peer);

/* A process of a self-started tool's namespace has gone, finalized or
 * not. The host did not start it and may never be told it left, so this
 * is what retires it: the peer at once, its rank entry when no connected
 * process holds that rank, and the namespace - with everything the server
 * held for it - when no process is left in it. A tool that comes back
 * builds them again */
PMIX_EXPORT void pmix_server_tool_departed(pmix_peer_t *peer);

/* Is any process connected to this server under this name? Progress
 * thread only */
PMIX_EXPORT bool pmix_server_tool_connected(const pmix_proc_t *proc);

PMIX_EXPORT pmix_status_t pmix_server_fabric_register(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                                      pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_fabric_update(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                                    pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_fabric_get_vertex_info(pmix_server_caddy_t *cd,
                                                             pmix_buffer_t *buf,
                                                             pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_fabric_get_device_index(pmix_server_caddy_t *cd,
                                                              pmix_buffer_t *buf,
                                                              pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_device_dists(pmix_server_caddy_t *cd,
                                                   pmix_buffer_t *buf,
                                                   pmix_device_dist_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_refresh_cache(pmix_server_caddy_t *cd,
                                                    pmix_buffer_t *buf,
                                                    pmix_op_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_resblk(pmix_server_caddy_t *cd,
                                             pmix_buffer_t *buf,
                                             pmix_op_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_session_ctrl(pmix_server_caddy_t *cd,
                                                   pmix_buffer_t *buf,
                                                   pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT pmix_status_t pmix_server_resolve_peers(pmix_server_caddy_t *cd,
                                                    pmix_buffer_t *buf,
                                                    pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT void pmix_server_locally_resolve_peers(int sd, short args, void *cbdata);

PMIX_EXPORT pmix_status_t pmix_server_resolve_node(pmix_server_caddy_t *cd,
                                                   pmix_buffer_t *buf,
                                                   pmix_info_cbfunc_t cbfunc);

PMIX_EXPORT void pmix_server_locally_resolve_node(int sd, short args, void *cbdata);

/* Work out PMIX_ANL_MAP for a job whose host did not supply it, from the
 * node list and per-node local peers this server holds, and store it as
 * job-level data for the job. Returns PMIX_SUCCESS only when the value
 * was stored. Fails, storing nothing, when the data held does not place
 * every rank exactly once or the placement cannot be expressed within
 * the PMI-2 value limit. Must be called on the progress thread. */
pmix_status_t pmix_server_compute_anl_map(pmix_namespace_t *nptr);

PMIX_EXPORT pmix_status_t pmix_server_process_grpinfo(size_t ctxid,
                                                      pmix_info_t *pinfo,
                                                      size_t npinfo);

/* An info that is supposed to carry an array of some element type carries
 * whatever the sender actually put there. Everything screened with this
 * arrives either off the wire from a local client or down from the host,
 * so reading the union on the strength of the key alone means
 * dereferencing a pointer the sender chose - or walking past the end of a
 * correctly-tagged array of some other type. Confirm the value is a data
 * array, of the element type we are about to cast it to, and long enough
 * to index. */
PMIX_EXPORT bool pmix_server_valid_darray(const pmix_info_t *info,
                                          pmix_data_type_t type,
                                          size_t minsz);

/* The host-server completion callbacks the switchyard hands to its
 * up-calls. Each one may run in the host's thread context, so each does
 * nothing but thread-shift onto the progress thread, landing in a static
 * handler that packs the reply and queues it. They live beside the
 * command families they answer - operation completions in
 * pmix_server_op_replies.c, host-supplied results in
 * pmix_server_info_replies.c - and server_switchyard is their only
 * caller. */
PMIX_EXPORT void pmix_server_modex_cbfunc(pmix_status_t status, const char *data, size_t ndata,
                                          void *cbdata, pmix_release_cbfunc_t relfn,
                                          void *relcbdata);
PMIX_EXPORT void pmix_server_get_cbfunc(pmix_status_t status, const char *data, size_t ndata,
                                        void *cbdata, pmix_release_cbfunc_t relfn,
                                        void *relcbdata);
PMIX_EXPORT void pmix_server_cnct_cbfunc(pmix_status_t status, void *cbdata);
PMIX_EXPORT void pmix_server_discnct_cbfunc(pmix_status_t status, void *cbdata);
PMIX_EXPORT void pmix_server_spawn_cbfunc(pmix_status_t status, char *nspace, void *cbdata);
PMIX_EXPORT void pmix_server_lookup_cbfunc(pmix_status_t status, pmix_pdata_t pdata[],
                                           size_t ndata, void *cbdata);
PMIX_EXPORT void pmix_server_events_cbfunc(pmix_status_t status, void *cbdata);
PMIX_EXPORT void pmix_server_iofreg_cbfunc(pmix_status_t status, void *cbdata);
PMIX_EXPORT void pmix_server_iofdereg_cbfunc(pmix_status_t status, void *cbdata);

PMIX_EXPORT void pmix_server_alloc_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                          void *cbdata, pmix_release_cbfunc_t release_fn,
                                          void *release_cbdata);
PMIX_EXPORT void pmix_server_query_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                          void *cbdata, pmix_release_cbfunc_t release_fn,
                                          void *release_cbdata);
PMIX_EXPORT void pmix_server_sessctrl_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                             void *cbdata, pmix_release_cbfunc_t release_fn,
                                             void *release_cbdata);
PMIX_EXPORT void pmix_server_jctrl_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                          void *cbdata, pmix_release_cbfunc_t release_fn,
                                          void *release_cbdata);
PMIX_EXPORT void pmix_server_monitor_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                            void *cbdata, pmix_release_cbfunc_t release_fn,
                                            void *release_cbdata);
PMIX_EXPORT void pmix_server_cred_cbfunc(pmix_status_t status, pmix_byte_object_t *credential,
                                         pmix_info_t info[], size_t ninfo, void *cbdata);
PMIX_EXPORT void pmix_server_validate_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo,
                                             void *cbdata);
PMIX_EXPORT void pmix_server_fabric_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                           void *cbdata, pmix_release_cbfunc_t release_fn,
                                           void *release_cbdata);
PMIX_EXPORT void pmix_server_dist_cbfunc(pmix_status_t status, pmix_device_distance_t *dist,
                                         size_t ndist, void *cbdata,
                                         pmix_release_cbfunc_t release_fn, void *release_cbdata);
PMIX_EXPORT void pmix_server_respeers_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo,
                                             void *cbdata, pmix_release_cbfunc_t release_fn,
                                             void *release_cbdata);
PMIX_EXPORT void pmix_server_resnodes_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo,
                                             void *cbdata, pmix_release_cbfunc_t release_fn,
                                             void *release_cbdata);

PMIX_EXPORT extern pmix_server_module_t pmix_host_server;

/* How much of the module the original PMIx_server_init and
 * PMIx_tool_set_server_module symbols take: every member through
 * client_connected2, which is what a host built against v4.0's headers
 * has. Those symbols are not told the size of the host's structure, and
 * every release before v7.0 has at least this much of it, so nothing is
 * read past the end of any of them. A host built against v5.0 or v6.x
 * headers has more, and the unsized-module message in
 * help-pmix-server.txt tells it which members are not called and how to
 * have them called */
#define PMIX_SERVER_MODULE_UNSIZED offsetof(pmix_server_module_t, session_control)

/* Take the host's module into pmix_host_server: the first modsize bytes
 * of it, in whole members, and NULL for every member past them */
PMIX_EXPORT void pmix_server_set_host_module(const pmix_server_module_t *module,
                                             size_t modsize);
PMIX_EXPORT extern pmix_server_globals_t pmix_server_globals;

/* Has this process as many of something as it may? "held" is one of the
 * counts in its pmix_rank_info_t */
static inline bool pmix_server_at_limit(size_t held)
{
    return pmix_server_globals.count_limit <= held;
}

/* Is there no room for this much more of what this process sent? "held" is
 * its nbytes, and whatever else is to be counted with it */
static inline bool pmix_server_at_byte_limit(size_t held, size_t more)
{
    return pmix_server_globals.byte_limit < held ||
           pmix_server_globals.byte_limit - held < more;
}

/* The memory an array of directives takes */
PMIX_EXPORT size_t pmix_server_info_bytes(const pmix_info_t info[], size_t ninfo);

static inline pmix_peer_t* pmix_get_peer_object(const pmix_proc_t *proc)
{
    pmix_peer_t *peer;
    int n;

    for (n=0; n < pmix_server_globals.clients.size; n++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL == peer) {
            continue;
        }
        if (PMIX_CHECK_NSPACE(proc->nspace, peer->info->pname.nspace) &&
            proc->rank == peer->info->pname.rank) {
            return peer;
        }
    }
    return NULL;
}

// Utilities
PMIX_EXPORT pmix_server_trkr_t *pmix_server_get_tracker(char *id, pmix_proc_t *procs,
                                                        size_t nprocs, pmix_cmd_t type);

PMIX_EXPORT pmix_server_trkr_t *pmix_server_new_tracker(char *id, pmix_proc_t *procs,
                                                        size_t nprocs, pmix_cmd_t type);

/* Record that every local participant of this tracker has had its
 * contribution delivered, so the next one can carry only what changes
 * from here. Call it only once the fence has completed successfully -
 * never from the collection, and never on the host merely accepting the
 * bucket, since the host can still fail the collective after that. See
 * the comment on the definition. */
PMIX_EXPORT void pmix_server_modex_contributed(pmix_server_trkr_t *trk);

/* Count a contributing peer's namespace into a tracker's expected local
 * participant count, if pmix_server_new_tracker could not. Call it for
 * every contribution, immediately before the caddy is appended to
 * local_cbs - it is a no-op for a namespace already counted. */
PMIX_EXPORT void pmix_server_trk_join(pmix_server_trkr_t *trk, pmix_peer_t *peer);

/* The same, keyed on the namespace rather than a contributing peer, for
 * the registration paths: a namespace registering is the other moment at
 * which a tracker built before we had heard of it can be repaired. */
PMIX_EXPORT bool pmix_server_trk_count_nspace(pmix_server_trkr_t *trk,
                                              pmix_namespace_t *nptr);

/* How many of nptr's local procs the participant list names, each
 * counted once however often it is named. Returns false when that
 * cannot be settled yet. Shared by the fence family and groups. */
PMIX_EXPORT bool pmix_server_count_local_participants(const pmix_proc_t *pcs, size_t npcs,
                                                      pmix_namespace_t *nptr, size_t *count,
                                                      pmix_list_t *excluded);

/* add a rank to, or take it off, a list of pmix_proclist_t - compared
 * exactly, and added once. Remove reports whether it was there, and has
 * whether it is there. */
PMIX_EXPORT bool pmix_server_proclist_add(pmix_list_t *list, const char *nspace,
                                          pmix_rank_t rank);
PMIX_EXPORT bool pmix_server_proclist_remove(pmix_list_t *list, const char *nspace,
                                             pmix_rank_t rank);
PMIX_EXPORT bool pmix_server_proclist_has(pmix_list_t *list, const char *nspace,
                                          pmix_rank_t rank);

/* the local participants a collective has accounted for - see
 * pmix_server_trk_complete */
PMIX_EXPORT size_t pmix_server_trk_accounted(pmix_server_trkr_t *trk);
PMIX_EXPORT pmix_status_t pmix_server_build_proc_info(pmix_rank_info_t *info,
                                                      bool include_scope,
                                                      pmix_info_t *xfer,
                                                      bool *have_data);

/* The fewest tombstones a rank's modex log may hold, however few live
 * keys it has: past max(live keys, this), the participant-set mark
 * furthest behind is dropped (see pmix_rank_info_t). */
#define PMIX_MODEX_MIN_TOMBSTONES 64

/** Tell our local clients in this nspace - or all of them, for NULL -
 *  that a datastore segment has been added to. Each peer's own gds
 *  module decides what, if anything, it needs to hear. */
PMIX_EXPORT void pmix_server_notify_gds_update(const char *nspace);

/* Tell the local clients and tools that may be answered from what we hold
 * of proc's job (pmix_server_peer_may_use_copy) that a key of proc has
 * been deleted, so their cached copies go too. "skip" is the
 * peer that asked for the deletion and has already applied it, or NULL.
 *
 * Between pmix_server_deleted_begin() and pmix_server_deleted_end() the
 * keys are gathered instead, and each peer is sent one notice listing
 * the keys of one process, rather than one notice per key. A key of
 * another process, or with another skip, sends what was gathered first,
 * as does gathering 1 MiB of key names. A job we hold no namespace for
 * is told to everyone. Progress thread only; the two calls nest. */
PMIX_EXPORT void pmix_server_notify_deleted(const pmix_proc_t *proc,
                                            pmix_scope_t scope,
                                            const char *key,
                                            pmix_peer_t *skip);
PMIX_EXPORT void pmix_server_deleted_begin(void);
PMIX_EXPORT void pmix_server_deleted_end(void);

PMIX_EXPORT pmix_status_t pmix_server_collect_data(pmix_server_trkr_t *trk,
                                                   pmix_buffer_t *buf);

PMIX_EXPORT bool pmix_server_trk_complete(pmix_server_trkr_t *trk);

PMIX_EXPORT void pmix_server_set_collective_status(pmix_info_t *info, size_t ninfo,
                                                   pmix_status_t status);

PMIX_EXPORT pmix_status_t pmix_server_get_collective_status(pmix_info_t *info, size_t ninfo);

/* Tell the host which local procs took part in a collective: set
 * PMIX_LOCAL_PARTICIPANTS in *info to the callers on the ncbs lists of
 * pmix_server_caddy_t, sorted and without repeats, a namespace all of whose
 * local procs called given once as PMIX_RANK_LOCAL_PEERS. Any such entry
 * already there is replaced; a new one goes ahead of the slots the
 * handlers seed at the end (PMIX_SORTED_PROC_ARRAY,
 * PMIX_LOCAL_COLLECTIVE_STATUS), so those keep their places. Exported for
 * the unit test. */
PMIX_EXPORT pmix_status_t pmix_server_set_participants(pmix_info_t **info, size_t *ninfo,
                                                       pmix_list_t *const cbs[], size_t ncbs);

/* the same, for a tracker about to be handed to the host */
PMIX_EXPORT pmix_status_t pmix_server_trk_set_participants(pmix_server_trkr_t *trk);

/* Hand a fence, connect or disconnect tracker still collecting to the host
 * now, with PMIX_ERR_TIMEOUT as its local status and the participants it
 * has: PMIX_SUCCESS if handed up, PMIX_ERR_NOT_FOUND if it is no longer
 * collecting, PMIX_ERR_NOT_SUPPORTED if there is no host to hand it to - a
 * strictly local collective, or a host without the entry point - in which
 * case the caller fails it locally as before. */
PMIX_EXPORT pmix_status_t pmix_server_trk_expire(pmix_server_trkr_t *trk);

/* The same for a group construct or destruct still collecting under this
 * ID; PMIX_ERR_NOT_FOUND if there is none. */
PMIX_EXPORT pmix_status_t pmix_server_grp_expire(pmix_group_operation_t op, const char *id);

/* the two lost-connection entry points, one per tracker family - both
 * account only for an abnormal termination (a peer that called
 * PMIx_Finalize remains an expected participant and is ignored) */
PMIX_EXPORT void pmix_server_trk_peer_lost(pmix_peer_t *peer);

PMIX_EXPORT void pmix_server_grp_peer_lost(pmix_peer_t *peer);

/* a connection has closed, whether its process finalized or was lost: let
 * go of the group operations that only it was waiting on */
PMIX_EXPORT void pmix_server_grp_peer_closed(const pmix_peer_t *peer);

/* the same two, for a process the caller has already judged lost and may
 * know only by name */
PMIX_EXPORT void pmix_server_trk_proc_lost(const pmix_proc_t *proc);

PMIX_EXPORT void pmix_server_grp_proc_lost(const pmix_proc_t *proc);

/* A local rank will never contribute again - its connection dropped without
 * a finalize, or the host deregistered it: take it out of its namespace's
 * count of local procs and out of every collective in flight, once, however
 * many of those we learn of. Callers decide; this does the accounting. */
PMIX_EXPORT void pmix_server_rank_lost(pmix_namespace_t *nptr, pmix_rank_info_t *info);

/* A rank counted out by pmix_server_rank_lost is back - it connected
 * again, or the host registered it again: count it in again. */
PMIX_EXPORT void pmix_server_rank_returned(pmix_namespace_t *nptr, pmix_rank_info_t *info);

/* The host registered a rank its namespace's first registration did not
 * count: the job grew onto this node. Count it in from here on; a
 * collective counted before that growth (epoch) does not wait for it, but
 * counts it if it calls (the two below). */
PMIX_EXPORT void pmix_server_rank_added(pmix_namespace_t *nptr, pmix_rank_info_t *info);

/* What an update of a registered namespace changes in the job's layout:
 * from the node and process maps it carries, and any node, app or process
 * arrays and lone node or app keys, the PMIX_NODE_INFO_ARRAY,
 * PMIX_APP_INFO_ARRAY and PMIX_PROC_INFO_ARRAY entries - and the job-level
 * PMIX_NODE_LIST and PMIX_NUM_NODES - that differ from what this server
 * holds. Appended to out as pmix_infolist_t, for PMIX_GDS_ADD_JOB_DATA.
 * See pmix_server_job_layout.c. */
PMIX_EXPORT pmix_status_t pmix_server_job_layout_update(pmix_namespace_t *nptr,
                                                        pmix_info_t info[], size_t ninfo,
                                                        pmix_list_t *out);

/* The ranks of a job, in ascending order - what its wildcard rank
 * stands for. A host that shrinks a running job does not renumber the
 * ranks that remain, so they need not be 0 through the job's size less
 * one. They are the ranks the host's maps place on the job's nodes when
 * those account for the whole job, and 0 through the size less one
 * otherwise. *ranks is NULL, and *nranks zero, for a job of no known
 * size. The caller frees *ranks. See pmix_server_job_layout.c. */
PMIX_EXPORT pmix_status_t pmix_server_job_ranks(pmix_namespace_t *nptr, pmix_rank_t **ranks,
                                                size_t *nranks);

PMIX_EXPORT void pmix_server_trk_rank_added(const pmix_proc_t *proc, uint32_t epoch);

PMIX_EXPORT void pmix_server_grp_rank_added(const pmix_proc_t *proc, uint32_t epoch);

/* An update dropped n procs of nspace that had not arrived, from the room
 * the growth numbered epoch made (0: the registration's own count). Each
 * collective that counted them stops waiting for them - see
 * set_local_count() in pmix_server_registration.c */
PMIX_EXPORT void pmix_server_trk_room_dropped(const char *nspace, uint32_t epoch, size_t n);

PMIX_EXPORT void pmix_server_grp_room_dropped(const char *nspace, uint32_t epoch, size_t n);

PMIX_EXPORT void pmix_server_grp_member_left(const char *grpid, const pmix_proc_t *proc);

/* Re-drive any in-flight group block whose definition was waiting on a
 * namespace that has just been registered - the group-family counterpart
 * of pmix_pending_nspace_requests, called from the same two sites - or on
 * one that has just ended. */
PMIX_EXPORT void pmix_server_grp_check_pending(void);

/* Whether a namespace this server does not hold is one that has ended here:
 * the host deregistered it, or the last process of a self-started tool's
 * left. It has no process on this node and is not about to, where one that
 * was never registered may simply not have been yet. Only the most recent
 * are remembered. False for a namespace the server holds, including a new
 * one under the name of one that ended. */
PMIX_EXPORT bool pmix_server_nspace_has_ended(const char *nspace);

/* The leader of invitations has gone: its connection (peer), or the proc
 * the host deregistered (proc, whose rank may be PMIX_RANK_WILDCARD).
 * Every invitation it leads that has not resolved is aborted */
PMIX_EXPORT void pmix_server_grp_leader_departed(const pmix_peer_t *peer,
                                                 const pmix_proc_t *proc);

/* Drop any group invitation still in flight. The invitation list is
 * private to pmix_server_group.c and is not one of the pmix_server_globals
 * lists PMIx_server_finalize destructs, so it needs its own teardown or it
 * carries into the next PMIx_server_init in this process. */
PMIX_EXPORT void pmix_server_grp_finalize(void);

/* The membership of the groups this server's clients belong to - see
 * pmix_server_grpmbr.c. A synchronous construct is recorded in the host's
 * order; an invited group sorted (sort), as clients have always held it.
 * The same membership again under a held ID is a success that changes
 * nothing; another is PMIX_ERR_EXISTS, reported, and the record kept */
PMIX_EXPORT pmix_status_t pmix_server_grp_record(const char *grpid, const pmix_proc_t *members,
                                                 size_t nmembers, size_t ctxid, bool notterm,
                                                 bool sort);
PMIX_EXPORT pmix_group_t *pmix_server_grp_find(const char *grpid);
/* whether a group ID is the name of a job this server knows: its own, one
 * the host registered, or one with clients or tools here */
PMIX_EXPORT bool pmix_server_grp_id_is_nspace(const char *grpid);
PMIX_EXPORT void pmix_server_grp_drop(const char *grpid);
/* a member left - and the group is dropped once no member is local */
PMIX_EXPORT void pmix_server_grp_remove_member(const char *grpid, const pmix_proc_t *proc);
/* drop the groups no local process is part of any more - once a job is
 * deregistered */
PMIX_EXPORT void pmix_server_grp_sweep(void);
/* Replace each proc naming a recorded group - its ID with
 * PMIX_RANK_WILDCARD for every member, or with a group rank for one - by
 * the members it names, dropping duplicates. The array returned is the
 * caller's, and is a copy even when nothing named a group. A group rank
 * past the membership is PMIX_ERR_NOT_FOUND */
PMIX_EXPORT pmix_status_t pmix_server_grp_expand(const pmix_proc_t *in, size_t nin,
                                                 pmix_proc_t **out, size_t *nout);
/* the same, replacing an array the caller owns (a PMIX_PROC_CREATE'd one) -
 * unless it names no group, when it is left as it came */
PMIX_EXPORT pmix_status_t pmix_server_grp_expand_procs(pmix_proc_t **procs, size_t *nprocs);
/* Is the peer among the (expanded) participants - by its rank, or by its
 * job with PMIX_RANK_WILDCARD, PMIX_RANK_LOCAL_NODE or
 * PMIX_RANK_LOCAL_PEERS? A fence, connect, disconnect, or group construct
 * or destruct is only for its participants, and a client that relies on
 * us for its groups no longer checks for itself. The server, making the
 * request for its host, always is */
PMIX_EXPORT bool pmix_server_grp_is_participant(const pmix_peer_t *peer,
                                                const pmix_proc_t *procs, size_t nprocs);
/* the members of a group other than self, for a leave's range -
 * PMIX_ERR_NOT_FOUND for a group not held here, PMIX_ERR_NOT_A_MEMBER
 * when self is not one of its members */
PMIX_EXPORT pmix_status_t pmix_server_grp_others(const char *grpid, const pmix_proc_t *self,
                                                 pmix_proc_t **out, size_t *nout);
/* a group event delivered by the host */
PMIX_EXPORT void pmix_server_grp_host_event(pmix_status_t status, const pmix_proc_t *source,
                                            const pmix_info_t *info, size_t ninfo);
PMIX_EXPORT void pmix_server_grpmbr_finalize(void);

/* Does this entry belong somewhere other than a job's own job-level
 * table - a map, a realm array, a programming-model key, or a lone key
 * naming the session, node or app realm?
 *
 * Both paths by which a host revises a running job ask this, because
 * both hand what they collect to PMIX_GDS_ADD_JOB_DATA, which files
 * job-level VALUES. An entry that belongs to another realm cannot be
 * filed there: it would be stored under its own key where no reader of
 * its realm looks, and - since the "has this changed?" test also asks
 * the job-level table - would count as changed on every restatement.
 * See the note on the definition. */
PMIX_EXPORT bool pmix_server_job_update_is_elsewhere(const pmix_info_t *entry);

/**** WHAT THE HOST IS ASKED ****/

/* The host answers a request by calling the function it was given with the
 * cbdata it was given - on any thread, at any time, and so perhaps after
 * this server was finalized, or finalized and initialized again. What it is
 * given as cbdata is therefore not an object of ours. It is the number of a
 * record of the request, which holds our callback and its cbdata.
 *
 * The answer takes the record. An answer that finds none does nothing but
 * give back the data that came with it: the server was finalized, the host
 * had answered already, or it had returned an error from the request.
 *
 * PMIX_HOST_UPCALL makes a request:
 *
 *   PMIX_HOST_UPCALL(rc, op, publish, opcbfunc, cd, &proc, cd->info, cd->ninfo);
 *
 * calls pmix_host_server.publish(&proc, cd->info, cd->ninfo, ...), whose
 * answer goes to opcbfunc(status, cd), and puts what the host returned in
 * rc - PMIX_ERR_NOMEM, with the host not called, if there is no memory for
 * the record. The second argument says which kind of callback it is. Use it for
 * every up-call that has a callback. */
#define PMIX_HOST_UPCALL(_rc, _kind, _fn, _cbfunc, _cbdata, ...)                          \
    do {                                                                                  \
        void *_hostreq = pmix_host_request_##_kind(_cbfunc, _cbdata);                     \
        (_rc) = (NULL == _hostreq)                                                        \
                    ? PMIX_ERR_NOMEM                                                      \
                    : pmix_host_requested(_hostreq,                                       \
                                          pmix_host_server._fn(__VA_ARGS__,               \
                                                               pmix_host_answer_##_kind,  \
                                                               _hostreq));                \
    } while (0)

/* the cbdata to give the host, or NULL if there is no memory for it */
PMIX_EXPORT void *pmix_host_request_op(pmix_op_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void *pmix_host_request_info(pmix_info_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void *pmix_host_request_modex(pmix_modex_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void *pmix_host_request_lookup(pmix_lookup_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void *pmix_host_request_spawn(pmix_spawn_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void *pmix_host_request_cred(pmix_credential_cbfunc_t cbfunc, void *cbdata);
PMIX_EXPORT void *pmix_host_request_valid(pmix_validation_cbfunc_t cbfunc, void *cbdata);

/* the callbacks to give it */
PMIX_EXPORT void pmix_host_answer_op(pmix_status_t status, void *cbdata);
PMIX_EXPORT void pmix_host_answer_info(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                                       void *cbdata, pmix_release_cbfunc_t release_fn,
                                       void *release_cbdata);
PMIX_EXPORT void pmix_host_answer_modex(pmix_status_t status, const char *data, size_t ndata,
                                        void *cbdata, pmix_release_cbfunc_t release_fn,
                                        void *release_cbdata);
PMIX_EXPORT void pmix_host_answer_lookup(pmix_status_t status, pmix_pdata_t data[],
                                         size_t ndata, void *cbdata);
PMIX_EXPORT void pmix_host_answer_spawn(pmix_status_t status, pmix_nspace_t nspace,
                                        void *cbdata);
PMIX_EXPORT void pmix_host_answer_cred(pmix_status_t status, pmix_byte_object_t *credential,
                                       pmix_info_t info[], size_t ninfo, void *cbdata);
PMIX_EXPORT void pmix_host_answer_valid(pmix_status_t status, pmix_info_t info[],
                                        size_t ninfo, void *cbdata);

/* what the host returned from the request: anything but PMIX_SUCCESS means
 * that it will not answer, and the record goes */
PMIX_EXPORT pmix_status_t pmix_host_requested(void *req, pmix_status_t rc);

/* Requests are recorded from an init until pmix_host_requests_close(),
 * which drops the records there are and waits for the answers that are
 * being delivered on other threads. An answer after that finds nothing, so
 * no event is posted for one. Call it while the progress thread still runs,
 * so that what those answers posted is acted on. */
PMIX_EXPORT void pmix_host_requests_open(void);
PMIX_EXPORT void pmix_host_requests_close(void);

#endif // PMIX_SERVER_OPS_H
