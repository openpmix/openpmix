/* -*- C -*-
 *
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2006 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2011 Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2012-2013 Los Alamos National Security, Inc. All rights reserved.
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/**
 * @file
 *
 * Buffer management types.
 */

#ifndef PMIX_PTL_TYPES_H_
#define PMIX_PTL_TYPES_H_

#include "src/include/pmix_config.h"
#include "src/include/pmix_types.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_SYS_UN_H
#    include <sys/un.h>
#endif
#ifdef HAVE_SYS_UIO_H
#    include <sys/uio.h>
#endif
#ifdef HAVE_NET_UIO_H
#    include <net/uio.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#include <event.h>

#include "src/class/pmix_list.h"
#include "src/include/pmix_stdatomic.h"
#include "src/mca/bfrops/bfrops_types.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"
#include "src/util/pmix_output.h"

BEGIN_C_DECLS

// forward declaration
struct pmix_peer_t;
struct pmix_ptl_module_t;

/* define a process type */
typedef struct {
    uint32_t type;
    uint8_t major;
    uint8_t minor;
    uint8_t release;
    uint8_t flag; // see pmix_ptl_base_set_flag for definition of values
} pmix_proc_type_t;

#define PMIX_MAJOR_WILDCARD   255
#define PMIX_MINOR_WILDCARD   255
#define PMIX_RELEASE_WILDCARD 255

/* use 255 as WILDCARD for the release triplet values */
#define PMIX_PROC_TYPE_STATIC_INIT          \
    {                                       \
        .type = PMIX_PROC_UNDEF,            \
        .major = PMIX_MAJOR_WILDCARD,       \
        .minor = PMIX_MINOR_WILDCARD,       \
        .release = PMIX_RELEASE_WILDCARD,   \
        .flag = 0                           \
    }

/* Define process types - we use a bit-mask as procs can
 * span multiple types */
#define PMIX_PROC_UNDEF           0x00000000
#define PMIX_PROC_CLIENT          0x00000001 // simple client process
#define PMIX_PROC_SERVER          0x00000002 // simple server process
#define PMIX_PROC_TOOL            0x00000004 // simple tool
#define PMIX_PROC_SINGLETON_ACT   0x00000008 // self-started client process
#define PMIX_PROC_SINGLETON       (PMIX_PROC_CLIENT | PMIX_PROC_SINGLETON_ACT)
#define PMIX_PROC_LAUNCHER_ACT    0x10000000 // process acting as launcher
#define PMIX_PROC_LAUNCHER        (PMIX_PROC_TOOL | PMIX_PROC_SERVER | PMIX_PROC_LAUNCHER_ACT)
#define PMIX_PROC_CLIENT_LAUNCHER (PMIX_PROC_LAUNCHER | PMIX_PROC_CLIENT)
#define PMIX_PROC_CLIENT_TOOL_ACT 0x20000000
#define PMIX_PROC_CLIENT_TOOL     (PMIX_PROC_TOOL | PMIX_PROC_CLIENT | PMIX_PROC_CLIENT_TOOL_ACT)
#define PMIX_PROC_GATEWAY_ACT     0x40000000
#define PMIX_PROC_GATEWAY         (PMIX_PROC_SERVER | PMIX_PROC_GATEWAY_ACT)
#define PMIX_PROC_SCHEDULER_ACT   0x80000000
#define PMIX_PROC_SCHEDULER       (PMIX_PROC_SERVER | PMIX_PROC_SCHEDULER_ACT)
#define PMIX_PROC_SYS_CTRLR_ACT   0x01000000
#define PMIX_PROC_SYS_CTRLR       (PMIX_PROC_SERVER | PMIX_PROC_SYS_CTRLR_ACT)


#define PMIX_SET_PEER_TYPE(a, b) (a)->proc_type.type |= (b)
#define PMIX_SET_PROC_TYPE(a, b) (a)->type |= (b)

/* define some convenience macros for testing proc type */
#define PMIX_PEER_IS_CLIENT(p)    (PMIX_PROC_CLIENT & (p)->proc_type.type)
#define PMIX_PEER_IS_SINGLETON(p) (PMIX_PROC_SINGLETON_ACT & (p)->proc_type.type)
#define PMIX_PEER_IS_SERVER(p)    (PMIX_PROC_SERVER & (p)->proc_type.type)
#define PMIX_PEER_IS_TOOL(p)      (PMIX_PROC_TOOL & (p)->proc_type.type)
#define PMIX_PEER_IS_LAUNCHER(p)  (PMIX_PROC_LAUNCHER_ACT & (p)->proc_type.type)
#define PMIX_PEER_IS_CLIENT_LAUNCHER(p) \
    ((PMIX_PROC_LAUNCHER_ACT & (p)->proc_type.type) && (PMIX_PROC_CLIENT & (p)->proc_type.type))
#define PMIX_PEER_IS_CLIENT_TOOL(p) \
    ((PMIX_PROC_CLIENT_TOOL_ACT & (p)->proc_type.type) && (PMIX_PROC_CLIENT & (p)->proc_type.type))
#define PMIX_PEER_IS_GATEWAY(p)   (PMIX_PROC_GATEWAY_ACT & (p)->proc_type.type)
#define PMIX_PEER_IS_SCHEDULER(p) (PMIX_PROC_SCHEDULER_ACT & (p)->proc_type.type)
#define PMIX_PEER_IS_SYS_CTRLR(p) (PMIX_PROC_SYS_CTRLR_ACT & (p)->proc_type.type)


#define PMIX_PROC_IS_CLIENT(p)   (PMIX_PROC_CLIENT & (p)->type)
#define PMIX_PROC_IS_SERVER(p)   (PMIX_PROC_SERVER & (p)->type)
#define PMIX_PROC_IS_TOOL(p)     (PMIX_PROC_TOOL & (p)->type)
#define PMIX_PROC_IS_LAUNCHER(p) (PMIX_PROC_LAUNCHER_ACT & (p)->type)
#define PMIX_PROC_IS_CLIENT_LAUNCHER(p) \
    ((PMIX_PROC_LAUNCHER_ACT & (p)->type) && (PMIX_PROC_CLIENT & (p)->type))
#define PMIX_PROC_IS_CLIENT_TOOL(p) \
    ((PMIX_PROC_CLIENT_TOOL_ACT & (p)->type) && (PMIX_PROC_CLIENT & (p)->type))
#define PMIX_PROC_IS_GATEWAY(p)   (PMIX_PROC_GATEWAY_ACT & (p)->type)
#define PMIX_PROC_IS_SCHEDULER(p) (PMIX_PROC_SCHEDULER_ACT & (p)->type)
#define PMIX_PROC_IS_SYS_CTRLR(p) (PMIX_PROC_SYS_CTRLR_ACT & (p)->type)


/* provide macros for setting the major, minor, and release values
 * just so people don't have to deal with the details of the struct */
/* Split a version string into the peer's major.minor.release.
 *
 * The string is not ours: it is a line out of a rendezvous file some
 * other process wrote, or the PMIX_VERSION environment variable. It is
 * read by pmix_ptl_base_parse_version (declared in base/base.h, which the
 * file expanding this includes), after a leading 'v': components it does
 * not carry are zero, and one that is not a version - no number where one
 * belongs, a component past 254 - is read as no release at all, 0.0.0.
 * With no string, the peer is a/b. */
#define PMIX_SET_PEER_VERSION(p, e, a, b)                                          \
    do {                                                                           \
        const char *_e1;                                                           \
        uint8_t _mj, _mn, _rl;                                                     \
        if (NULL != (e)) {                                                         \
            _e1 = ('v' == (e)[0]) ? &(e)[1] : (e);                                 \
            (void) pmix_ptl_base_parse_version(_e1, &_mj, &_mn, &_rl);             \
            PMIX_SET_PEER_MAJOR((p), _mj);                                         \
            PMIX_SET_PEER_MINOR((p), _mn);                                         \
            PMIX_SET_PEER_RELEASE((p), _rl);                                       \
        } else {                                                                   \
            PMIX_SET_PEER_MAJOR((p), (a));                                         \
            PMIX_SET_PEER_MINOR((p), (b));                                         \
        }                                                                          \
    } while (0)

#define PMIX_SET_PEER_MAJOR(p, a)   (p)->proc_type.major = (a)
#define PMIX_SET_PEER_MINOR(p, a)   (p)->proc_type.minor = (a)
#define PMIX_SET_PEER_RELEASE(p, a) (p)->proc_type.release = (a)
#define PMIX_SET_PROC_MAJOR(p, a)   (p)->major = (a)
#define PMIX_SET_PROC_MINOR(p, a)   (p)->minor = (a)
#define PMIX_SET_PROC_RELEASE(p, a) (p)->release = (a)

/* define some convenience macros for testing version */
#define PMIX_PEER_MAJOR_VERSION(p) (p)->proc_type.major
#define PMIX_PEER_MINOR_VERSION(p) (p)->proc_type.minor
#define PMIX_PEER_REL_VERSION(p)   (p)->proc_type.release
#define PMIX_PROC_MAJOR_VERSION(p) (p)->major
#define PMIX_PROC_MINOR_VERSION(p) (p)->minor
#define PMIX_PROC_REL_VERSION(p)   (p)->release
#define PMIX_PEER_IS_V21(p)        ((p)->proc_type.major == 2 && (p)->proc_type.minor == 1)
#define PMIX_PEER_IS_V3(p)         ((p)->proc_type.major == 3)
#define PMIX_PEER_IS_V40(p)        ((p)->proc_type.major == 4 && (p)->proc_type.minor == 0)
#define PMIX_PEER_IS_V41(p)        ((p)->proc_type.major == 4 && (p)->proc_type.minor == 1)

#define PMIX_PEER_TRIPLET(p, a, b, c)                                                      \
    ((PMIX_PEER_MAJOR_VERSION(p) == PMIX_MAJOR_WILDCARD || (a) == PMIX_MAJOR_WILDCARD      \
      || PMIX_PEER_MAJOR_VERSION(p) == (a))                                                \
     && (PMIX_PEER_MINOR_VERSION(p) == PMIX_MINOR_WILDCARD || (b) == PMIX_MINOR_WILDCARD   \
         || PMIX_PEER_MINOR_VERSION(p) == (b))                                             \
     && (PMIX_PEER_REL_VERSION(p) == PMIX_RELEASE_WILDCARD || (c) == PMIX_RELEASE_WILDCARD \
         || PMIX_PEER_REL_VERSION(p) == (c)))

#define PMIX_PROC_TRIPLET(p, a, b, c)                                                            \
    ((PMIX_PROC_MAJOR_VERSION(p) == PMIX_MAJOR_WILDCARD || PMIX_PROC_MAJOR_VERSION(p) == (a))    \
     && (PMIX_PROC_MINOR_VERSION(p) == PMIX_MINOR_WILDCARD || PMIX_PROC_MINOR_VERSION(p) == (b)) \
     && (PMIX_PROC_REL_VERSION(p) == PMIX_RELEASE_WILDCARD || PMIX_PROC_REL_VERSION(p) == (c)))

#define PMIX_PEER_IS_EARLIER(p, a, b, c) pmix_ptl_base_peer_is_earlier(p, a, b, c)

/****    MESSAGING STRUCTURES    ****/
typedef uint32_t pmix_ptl_tag_t;
/* define a range of "reserved" tags - these
 * are tags that are used for persistent recvs
 * within the system */
#define PMIX_PTL_TAG_NOTIFY    0
#define PMIX_PTL_TAG_HEARTBEAT 1
#define PMIX_PTL_TAG_IOF       2
/* IOF flow control travels on a tag of its own rather than sharing
 * PMIX_PTL_TAG_IOF. A flow-control message carries no data, so a
 * receiver multiplexing it onto the forwarded-output tag would have
 * to screen for it before reaching for anything the output layout
 * promises - and a peer too old to know about flow control would
 * unpack it as a truncated output message. Its own tag means such a
 * peer simply never receives one. */
#define PMIX_PTL_TAG_IOF_CONTROL 3
/* A server telling its local clients that a key has been deleted, so
 * their own copies of it go too. It gets its own tag for the same
 * reason flow control does: a peer too old to know about deletion
 * simply never receives one, where a shared tag would hand it a
 * message it would unpack as something else. */
#define PMIX_PTL_TAG_DATA_DELETE 4
/* A server telling its local clients that a datastore segment they may
 * be reading has been added to - a session whose description changed,
 * say - so they can map it and see the new data. The payload is opaque
 * here: it is packed and unpacked by the peer's own gds module, since
 * only that module knows what "a new segment" means for it.
 *
 * Its own tag, for the same reason as the two above: a peer too old to
 * know about it simply never receives one. */
#define PMIX_PTL_TAG_GDS_UPDATE 5

/* define the start of dynamic tags that are
 * assigned for send/recv operations */
#define PMIX_PTL_TAG_DYNAMIC 100

/* header for messages */
typedef struct {
    int32_t pindex;
    pmix_ptl_tag_t tag;
    uint32_t nbytes;
#if SIZEOF_SIZE_T == 8
    uint32_t padding;
#endif
} pmix_ptl_hdr_t;

/* define the messaging cbfunc */
typedef void (*pmix_ptl_cbfunc_t)(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr, pmix_buffer_t *buf,
                                  void *cbdata);

/* define a callback function for notifying that server connection
 * has completed */
typedef void (*pmix_ptl_connect_cbfunc_t)(pmix_status_t status, void *cbdata);

/* define a callback function for processing pending connections */
typedef void (*pmix_ptl_pending_cbfunc_t)(int sd, short args, void *cbdata);

/* structure for sending a message */
typedef struct {
    pmix_list_item_t super;
    pmix_event_t ev;
    pmix_ptl_hdr_t hdr;
    pmix_buffer_t *data;
    bool hdr_sent;
    char *sdptr;
    size_t sdbytes;
    /* how many of data's descriptors (data->fds) have gone out - see
     * "Descriptors travel with a message" in src/mca/ptl/base/AGENTS.md */
    size_t fds_sent;
} pmix_ptl_send_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_ptl_send_t);

/* How a message that never crossed a socket is to be matched against the
 * posted recvs - see pmix_ptl_base_post_loopback */
typedef enum {
    PMIX_PTL_LOOPBACK_NONE,     // read off a socket, or a one-way send to ourselves
    PMIX_PTL_LOOPBACK_REQUEST,  // a sendrecv we sent to ourselves
    PMIX_PTL_LOOPBACK_REPLY     // our server half's answer to one
} pmix_ptl_loopback_t;

/* structure for recving a message */
typedef struct {
    pmix_list_item_t super;
    pmix_event_t ev;
    struct pmix_peer_t *peer;
    int sd;
    pmix_ptl_hdr_t hdr;
    char *data;
    bool hdr_recvd;
    char *rdptr;
    size_t rdbytes;
    size_t rdalloc;   // bytes allocated at data so far - see recv_grow()
    pmix_ptl_loopback_t loopback;
    /* the descriptors that came with the message, in the order they were
     * sent. Ours until pmix_ptl_base_process_msg hands them to the buffer
     * it delivers; closed with the message otherwise */
    int *fds;
    size_t nfds;
} pmix_ptl_recv_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_ptl_recv_t);

/* structure for tracking posted recvs */
typedef struct {
    pmix_list_item_t super;
    pmix_event_t ev;
    struct pmix_peer_t *peer;
    uint32_t tag;
    pmix_ptl_cbfunc_t cbfunc;
    void *cbdata;
} pmix_ptl_posted_recv_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_ptl_posted_recv_t);

/* struct for posting send/recv request */
typedef struct {
    pmix_object_t super;
    volatile bool active;
    pmix_event_t ev;
    struct pmix_peer_t *peer;
    pmix_status_t status;
    pmix_buffer_t *bfr;
    pmix_ptl_cbfunc_t cbfunc;
    void *cbdata;
} pmix_ptl_sr_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_ptl_sr_t);

typedef struct {
    pmix_object_t super;
    volatile bool active;
    pmix_event_t ev;
    struct pmix_peer_t *peer;
    pmix_buffer_t *buf;
    pmix_ptl_tag_t tag;
} pmix_ptl_queue_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_ptl_queue_t);

/* define listener protocol types */
typedef uint16_t pmix_listener_protocol_t;
#define PMIX_PROTOCOL_UNDEF 0
#define PMIX_PROTOCOL_V2    2 // tcp

/* The groups of the process at the far end of a connection on the local
 * socket, as the kernel reported them when it connected - see
 * pmix_ptl_base_read_groups(). `read` is set once the kernel has answered:
 * `gid` is then the effective gid it reported, and `gids` the process's
 * groups, `gid` among them - or NULL when the kernel gave no list. Nothing
 * is set for a TCP connection */
typedef struct {
    bool read;
    gid_t gid;
    gid_t *gids;
    size_t ngids;
} pmix_kernel_groups_t;

/* connection support */
typedef struct {
    /* on pmix_ptl_base.pending_connections while its connect-ack is
     * still arriving */
    pmix_list_item_t super;
    pmix_event_t ev;
    /* drops the connection if its connect-ack has not all arrived within
     * ptl_base_connect_ack_timeout - armed only when that is non-zero */
    pmix_event_t timer;
    bool timer_active;
    pmix_listener_protocol_t protocol;
    struct pmix_ptl_module_t *transport; // the transport whose socket this is
    int sd;
    /* whose connection it is, while it is on
     * pmix_ptl_base.pending_connections (pmix_ptl_pending_owner_t *) */
    void *owner;
    /* the connect-ack as it arrives - it is read a piece at a time as
     * the socket delivers it, never waited for, so the place reached
     * is kept here between read events */
    pmix_ptl_hdr_t hdr;
    size_t hdr_recvd;
    char *msg;
    size_t msg_recvd;
    /* the payload bytes msg has room for (it is allocated one longer, for
     * a terminator) - counted in pmix_ptl_base.pending_bytes while msg is
     * held here */
    size_t msg_size;
    /* a local-socket connection whose offer has been answered: the
     * message arriving now is its credential */
    bool offered;
    bool need_id;
    /* the host names the tool, but the tool reads no name back */
    bool id_unsent;
    /* the tool named a namespace and no valid rank: the server gives it a
     * rank in that namespace when it is its turn to be asked about */
    bool rank_to_assign;
    bool nspace_created;
    bool rinfo_created;
    pmix_rnd_flag_t flag;
    pmix_proc_t proc;
    pmix_info_t *info;
    size_t ninfo;
    pmix_status_t status;
    struct sockaddr_storage addr;
    struct pmix_peer_t *peer;
    char *version;
    char *bfrops;
    char *psec;
    char *gds;
    /* the datastores a local-socket peer offered, comma-separated: its
     * namespace may change datastore before the peer is taken */
    char *gds_offered;
    pmix_bfrop_buffer_type_t buffer_type;
    char *cred;
    size_t len;
    uid_t uid;
    gid_t gid;
    /* the groups the kernel reported for a tool's connection, kept from
     * its validation until its peer is made */
    pmix_kernel_groups_t kgroups;
    pmix_proc_type_t proc_type;
    /* the psec module (pmix_psec_module_t *) the peer asked to be
     * validated with */
    void *psecmod;
    /* Everything below belongs to the connection until it is accepted,
     * and its destructor releases whatever is still here - so a refused
     * connection unwinds in one place. Accepting it hands each on (and
     * clears the field): the peer to the clients array, the socket to the
     * peer, a rank entry and namespace built for it to their lists. */
    /* the namespace (pmix_namespace_t *) and rank entry
     * (pmix_rank_info_t *) the connection will join - one reference each.
     * Neither is on its list yet if it was built here (nspace_created,
     * rinfo_created) */
    void *nptr;
    void *rinfo;
    /* the wire-format and datastore modules the peer asked for */
    void *bfropsmod;
    void *gdsmod;
    /* the connect-ack's trailing info, kept until it can be read */
    char *blob;
    size_t bloblen;
    /* what a client's info said: its pid, and its real ids. The pid is
     * replaced by the kernel's wherever the kernel reports one, and then
     * pid_from_kernel is set */
    pid_t pid;
    bool pid_from_kernel;
    /* when the process of that pid started, read as the pid was learned
     * for a client whose token it is to be bound to - pid_start_known is
     * false if it was not read, or could not be */
    uint64_t pid_start;
    bool pid_start_known;
    uint32_t realuid;
    uint32_t realgid;
    bool realuid_given;
    bool realgid_given;
    /* the connection token its info carried, if any */
    char *token;
    /* a client's token was checked for the rank it names, and its pid is
     * bound to the token once the connection is accepted */
    bool token_checked;
    /* the identity the host gave a tool that asked for one */
    pmix_proc_t assigned;
    /* this connection is counted in its rank entry's `connecting` while it
     * waits on the host - the destructor gives the count back */
    bool connecting;
    /* The host's answer. `answered` is set the moment its callback runs,
     * on whatever thread the host calls it from; `upcall_rc` holds an
     * error the up-call returned after the callback had already run */
    pmix_atomic_bool_t answered;
    /* what the host was given to answer with, from when it is asked about
     * this connection until the connection is released - see "What the
     * host answers with" in ptl_base_connection_hdlr.c */
    void *host_req;
    pmix_status_t upcall_rc;
    /* the server stopped waiting on the host's answer and refused the
     * process; the connection is kept only until that answer arrives */
    bool abandoned;
    /* a tool's connection on pmix_ptl_base.tool_late: its name is held
     * until the host's late answer, and any notice that follows it, are
     * done with */
    bool late_listed;
    /* a tool's connection on pmix_ptl_base.tool_asking: the host is
     * deciding on it */
    bool asking;
    /* a tool's connection counted among its uid's waiting tools - from
     * when it joins pmix_ptl_base.tool_queue until it leaves that queue
     * and tool_asking both, or is released */
    bool uid_counted;
    /* ... and, for a uid other than those pmix_ptl_base_host_side_uid
     * names, among pmix_ptl_base.foreign_tools too */
    bool foreign_counted;
    /* when the peer began to wait for the reply it reads next - the
     * connection's arrival - on a clock that only goes forward */
    struct timeval waiting;
    /* the seconds the host was given to answer in; 0 for no limit */
    int host_tmo;
} pmix_pending_connection_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_pending_connection_t);

/* listener objects */
typedef struct pmix_listener_t {
    pmix_list_item_t super;
    pmix_event_t ev;
    pmix_atomic_bool_t active;
    pmix_listener_protocol_t protocol;
    struct pmix_ptl_module_t *transport; // the transport whose socket this is
    int socket;
    char *varname;
    char *uri;
    uint32_t owner;
    bool owner_given;
    uint32_t group;
    bool group_given;
    uint32_t mode;
    pmix_ptl_pending_cbfunc_t cbfunc;
    /* accept() failed and is retried from retry_ev - see
     * pmix_ptl_base_accept_failed. nretries counts the retries of an
     * error that does not clear on its own, and warned that this run of
     * failures has been reported; a successful accept resets both */
    pmix_event_t retry_ev;
    bool paused;
    int nretries;
    bool warned;
} pmix_listener_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_listener_t);

#define PMIX_LISTENER_STATIC_INIT           \
{                                           \
    .super = PMIX_LIST_ITEM_STATIC_INIT,    \
    .active = false,                        \
    .protocol = PMIX_PROTOCOL_UNDEF,        \
    .socket = 0,                            \
    .varname = NULL,                        \
    .uri = NULL,                            \
    .owner = 0,                             \
    .owner_given = false,                   \
    .group = 0,                             \
    .group_given = false,                   \
    .mode = 0,                              \
    .cbfunc = NULL,                         \
    .paused = false,                        \
    .nretries = 0,                          \
    .warned = false                         \
}

/* The header carries a payload's length in 32 bits, so a buffer larger
 * than that cannot be framed: the length would be truncated, and the peer
 * would read the rest of the payload as the next message. Every send path
 * refuses such a buffer before it is queued. */
#define PMIX_PTL_MSG_TOO_BIG(b) \
    (NULL != (b) && (uint64_t) (b)->bytes_used > (uint64_t) UINT32_MAX)

/* provide a backdoor to the framework output for debugging */
PMIX_EXPORT extern int pmix_ptl_base_output;

/* Deliver a message to ourselves without a socket: the payload is taken
 * out of buf, which is released, and matched as the given kind. Returns
 * an error, with buf untouched, if the message could not be posted. */
PMIX_EXPORT pmix_status_t pmix_ptl_base_post_loopback(struct pmix_peer_t *peer,
                                                      pmix_ptl_tag_t tag,
                                                      pmix_buffer_t *buf,
                                                      pmix_ptl_loopback_t kind);

/* Queue snd to peer and count it against the peer's bounds; and whether
 * buf may be queued to peer at all - false once it would pass
 * ptl_base_max_queued_bytes or PMIX_PTL_MAX_QUEUED_FD_MSGS, when the
 * peer's connection is also shut down. Progress thread only. See
 * ptl_base_sendrecv.c */
PMIX_EXPORT void pmix_ptl_base_enqueue(struct pmix_peer_t *peer, pmix_ptl_send_t *snd);
PMIX_EXPORT bool pmix_ptl_base_queue_full(struct pmix_peer_t *peer, const pmix_buffer_t *buf);

#define PMIX_ACTIVATE_POST_MSG(ms)                                        \
    do {                                                                  \
        pmix_event_assign(&((ms)->ev), pmix_globals.evbase, -1, EV_WRITE, \
                          pmix_ptl_base_process_msg, (ms));               \
        PMIX_POST_OBJECT(ms);                                             \
        pmix_event_active(&((ms)->ev), EV_WRITE, 1);                      \
    } while (0)

/* queue a message to be sent to one of our procs - must
 * provide the following params:
 * p - pmix_peer_t of target recipient
 * t - tag to be sent to
 * b - buffer to be sent
 */
#define PMIX_SERVER_QUEUE_REPLY(r, p, t, b)                                                     \
    do {                                                                                        \
        pmix_ptl_send_t *snd;                                                                   \
        uint32_t nbytes;                                                                        \
        pmix_output_verbose(5, pmix_ptl_base_output,                                            \
                            "[%s:%d] queue callback called: reply to %s:%d on tag %d size %d",  \
                            __FILE__, __LINE__, (p)->info->pname.nspace, (p)->info->pname.rank, \
                            (t), (int) (b)->bytes_used);                                        \
        if ((p)->finalized || (p)->closed) {                                                    \
            /* finalized, or its connection is gone: nothing would send it */                   \
            (r) = PMIX_ERR_UNREACH;                                                             \
        } else if (PMIX_PTL_MSG_TOO_BIG(b)) {                                                   \
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);                                                 \
            (r) = PMIX_ERR_BAD_PARAM;                                                           \
        } else if ((pmix_peer_t *) (p) == pmix_globals.mypeer) {                                \
            /* the answer to a request we sent ourselves: we have no                            \
             * socket to queue it on, so hand it straight back to the                          \
             * recv waiting for it */                                                           \
            (r) = pmix_ptl_base_post_loopback((p), (t), (b), PMIX_PTL_LOOPBACK_REPLY);          \
        } else if (pmix_ptl_base_queue_full((p), (b))) {                                        \
            /* the peer is not reading what it is sent, and its                                 \
             * connection is being closed for it */                                             \
            (r) = PMIX_ERR_OUT_OF_RESOURCE;                                                     \
        } else {                                                                                \
            snd = PMIX_NEW(pmix_ptl_send_t);                                                    \
            /* an unchecked allocation here wrote through NULL and took                         \
             * the whole server down - every local client with it - for                         \
             * one reply that could not be queued. Every caller already                         \
             * handles a non-success "r" by releasing the buffer, since                         \
             * the finalized peer above answers the same way. The break                         \
             * leaves the enclosing do/while(0), which is the whole macro */                    \
            if (PMIX_UNLIKELY(NULL == snd)) {                                                   \
                (r) = PMIX_ERR_NOMEM;                                                           \
                break;                                                                          \
            }                                                                                   \
            snd->hdr.pindex = htonl(pmix_globals.pindex);                                       \
            snd->hdr.tag = htonl(t);                                                            \
            nbytes = (b)->bytes_used;                                                           \
            snd->hdr.nbytes = htonl(nbytes);                                                    \
            snd->data = (b);                                                                    \
            /* always start with the header */                                                  \
            snd->sdptr = (char *) &snd->hdr;                                                    \
            snd->sdbytes = sizeof(pmix_ptl_hdr_t);                                              \
            pmix_ptl_base_enqueue((p), snd);                                                    \
            /* ensure the send event is active */                                               \
            if (!(p)->send_ev_active && 0 <= (p)->sd) {                                         \
                (p)->send_ev_active = true;                                                     \
                PMIX_POST_OBJECT(snd);                                                          \
                pmix_event_add(&(p)->send_event, 0);                                            \
            }                                                                                   \
            (r) = PMIX_SUCCESS;                                                                 \
        }                                                                                       \
    } while (0)

#define CLOSE_THE_SOCKET(s)   \
    do {                      \
        if (0 <= (s)) {       \
            shutdown((s), 2); \
            close((s));       \
            (s) = -1;         \
        }                     \
    } while (0)

END_C_DECLS

#endif /* PMIX_PTL_TYPES_H */
