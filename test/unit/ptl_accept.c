/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * How a server accepts a connection - docs/how-things-work/connections.rst.
 *
 * Each case runs a real server in a forked child and drives it with a
 * hand-built connect-ack on a raw socket, using psec/native over TCP.
 *
 * A refused peer is told why. Every refusal sends a status before the
 * connection closes - an unknown namespace or rank, a security module the
 * server does not have, a connect-ack cut short, the host saying no, a
 * tool needing an identity nobody can give. Each case reads the specific
 * status.
 *
 * The identity is settled before the host is asked: a client registered
 * as another user is refused, and the host is never asked; one registered
 * as itself connects, and the host is asked once. On the local socket,
 * with munge (as root, with a live munged), a client presenting its rank's
 * token and a credential a process of the rank's uid encoded is refused
 * the same: the kernel names another uid for it.
 *
 * A peer naming a rank of a namespace registered as another uid is
 * answered as one naming a rank not registered. On the local socket - as for a namespace
 * not registered - the server's choice of wire format and buffer type is
 * the peer's, not the namespace's, and the client is refused
 * PMIX_ERR_INVALID_CRED; over TCP an unavailable security module is
 * PMIX_ERR_NOT_SUPPORTED for both, and a wire format other than the
 * namespace's PMIX_ERR_INVALID_CRED for both.
 *
 * A handshake does not hold the server. A peer that starts one and goes
 * quiet - with the handshake deadline disabled - leaves the server
 * answering a blocking call of its own.
 *
 * Nothing shared changes before the connection is accepted. A client the
 * host refuses leaves its namespace's wire format, version and its rank's
 * pid as they were; a refused second connection for a rank leaves the
 * rank pointing at its live connection; and a tool joining a known
 * namespace, whose host answers with some other name, neither renames the
 * namespace nor duplicates a rank entry.
 *
 * What the host is given: the security module that settled the identity
 * (PMIX_CRED_TYPE) for a client and a tool, and the pid the kernel names
 * - never one the peer sent; a tool whose process the server may not look
 * for is given none. A uid or gid in a client's own info is ignored - the identity is
 * the one the module settled.
 *
 * A process on the local transport has its groups, as the kernel reports
 * them, recorded on its accepted peer - a client's and a tool's alike. A
 * tool claiming one of those groups acts under it, and one claiming a gid
 * the process does not hold acts under its effective gid.
 *
 * A host that breaks the one-answer contract does not cost the server its
 * memory: a callback followed by an error return refuses the client with
 * the error, a callback made twice accepts it once, and a tool up-call
 * that "succeeds" without giving the tool an identity refuses the tool.
 *
 * The listener's own limits are refusals too, and send a status: a
 * connect-ack too large to accept, one that does not arrive in time, and
 * the oldest unfinished connection when the cap on them is reached, and
 * the oldest handshake when handshakes reach their share of that cap.
 * The payload buffers of unfinished connections grow as their bytes
 * arrive, and hold no more than ptl_base_max_pending_bytes between them:
 * when a buffer would take them past it the oldest connections holding
 * payload are dropped with PMIX_ERR_OUT_OF_RESOURCE, one that could not
 * fit the whole limit is dropped itself, the total returns to zero as
 * they close, and a client still connects.
 *
 * What the host may change while it is asked is re-checked: a client
 * deregistered, or its job deregistered, during its handshake is refused
 * before the host hears of it; a tool whose rank the host deregisters
 * during the up-call is refused. Two connections for a rank both waiting on
 * the host: only the first is passed to the host, the second is refused.
 * A bad credential is refused as such even with a malformed info
 * blob behind it - the blob is not read until the credential is checked.
 * A tool that needs an identity is refused if the host accepts it without
 * one.
 *
 * A namespace the host registers is a job of the host's. A tool that
 * named itself is refused with PMIX_ERR_EXISTS when the host registers a
 * namespace of its name during the up-call - with no ranks yet, or with
 * another user's - and the job stays the host's, which goes on to
 * register its processes; it is refused the same, before the host is
 * asked, naming a rank the host did not register in a namespace it did.
 * A tool the host names may join the namespace the host registers for
 * it, with no ranks, during the up-call.
 *
 * A tool of the legacy kind only v2.1 sends is sent the replies a v2.1
 * reader takes: after its status, the namespace the host gave it, then
 * the server's namespace and rank, then the last status.
 *
 * And the bookkeeping: a connect-ack whose version is not a version is
 * refused as malformed, and an accepted tool counts as a live process on
 * its rank.
 *
 * A rank has one connection at a time: a second one, while the first is
 * connected and has not finalized, is refused with PMIX_ERR_EXISTS before
 * the host is asked - a client's or a tool's, whichever holds the rank. A
 * rank whose first connection was lost, or finalized, can connect again -
 * including before the server has read the first one's close: with the
 * server's reads of it held, the close is found by looking. A connection
 * that closes while its process runs on - as an exec closes it - is lost
 * at once. A second connection from the pid the rank's live one was
 * accepted with is refused like any other, and leaves the first as it
 * was. A tool on a client's rank that finalizes leaves the rank to the
 * next connection.
 *
 * A rank's token is bound to the pid of the first client accepted with it
 * on the local socket. That process connects again after it disconnects
 * or finalizes; a client in another process - a forked child - presenting
 * the token is refused with PMIX_ERR_INVALID_CRED before the host is
 * asked, and the disconnect has not unbound it. A tool on the rank, once
 * the rank has no live connection, is taken from the bound process and
 * refused with PMIX_ERR_EXISTS from another, the host not asked; it is
 * refused with PMIX_ERR_EXISTS while a client of the rank is live; a tool
 * on a rank whose token is not bound is checked for the token alone; and
 * a tool's connection binds nothing, so a client in another process
 * connecting after it binds the token. Once the
 * host prepares the rank again, another process connects with the new
 * token and the old one is refused; the same after the host deregisters,
 * registers and prepares it. Registering the rank again keeps its token,
 * and another process then connects with it.
 *
 * The host decides on one tool at a time. With its answers held back:
 * of two tools of one name - self-named, or launched into a namespace
 * the host did not register - it is asked once, and the second is refused
 * once the first is accepted; a tool it refuses makes way for the next,
 * which it is then asked about; two tools of different names are put to
 * it one after the other; a waiting tool whose name the host gives
 * another tool is refused; and one that closes its connection while it
 * waits is never put to it. A uid other than the server's and root's may
 * have a quarter of the waiting tools, and a further tool of it is
 * refused with PMIX_ERR_OUT_OF_RESOURCE; root and the server's uid are
 * held to the cap alone. Each run of the queue passes over it once.
 *
 * Without PMIX_SERVER_ALLOW_FOREIGN_TOOLS a tool of another uid than the
 * server's is refused before the host is asked - but a tool of root's,
 * or of the uid the host named to PMIx_server_init as PMIX_USERID, is put
 * to the host. The refused tool's groups are not looked up, nor its credential
 * read.
 *
 * A real uid or gid sent with a value of another type is not given to the
 * host.
 *
 * The host is asked to answer within ptl_base_handshake_wait_time
 * (PMIX_TIMEOUT), and the server waits a little longer. A client or tool
 * whose answer is late is refused with PMIX_ERR_TIMEOUT; its rank, or
 * name, is held until the answer comes, and a late yes is followed by a
 * PMIX_ERR_LOST_CONNECTION naming it, while a late no is followed by
 * nothing. A client or tool that goes while the host decides, which the
 * host then accepts, is reported the same way.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/bfrops_types.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/psec/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/mca/ptl/base/ptl_base_handshake.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_getid.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <ftw.h>
#include <grp.h>
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sys/un.h>

/* PMIX_JOB_SIZE = n, for a registration. Each size is kept in static
 * storage, loaded once, so it outlives a non-blocking call; a uint32 value
 * holds no allocation, so nothing needs to be destructed */
static pmix_info_t *js_info(int n)
{
    static pmix_info_t cache[8];
    static bool loaded[8] = {false};
    uint32_t sz = (uint32_t) n;

    if (!loaded[n]) {
        PMIX_INFO_LOAD(&cache[n], PMIX_JOB_SIZE, &sz, PMIX_UINT32);
        loaded[n] = true;
    }
    return &cache[n];
}

#define AC_NSPACE  "accept.ns"
#define AC_TOOLNS  "accept.tool"
#define AC_OTHERNS "accept.other"
#define AC_VERSION "7.0.0"
/* an earlier release, and the wire format it speaks */
#define AC_TCP_VERSION "6.1.0"
#define AC_TCP_BFROPS  "v61"
#define AC_GDS     "hash"
#define AC_BFROPS  "v70"
#define AC_PID     424242

#define CHILD_PASS  0
#define CHILD_FAIL  1
#define CHILD_SETUP 2
/* the case has nothing to check here */
#define CHILD_SKIP  3

static int npass = 0;
static int nfail = 0;
/* the version a connect-ack names */
static const char *ack_version = AC_VERSION;
/* send this release's version over TCP rather than an earlier one's */
static bool ack_tcp_current = false;
/* connect to the server's local listener rather than its TCP one */
static bool ack_local = false;
/* the wire format a connect-ack names */
static const char *ack_bfrops = AC_BFROPS;
/* the buffer type a TCP connect-ack names */
static uint8_t ack_bftype = PMIX_BFROP_BUFFER_NON_DESC;
/* the datastores a connect-ack names */
static const char *ack_gds = AC_GDS;

/* A server of this release takes a peer of this release only on its local
 * socket, so over TCP a connect-ack - and the info blob it carries - claims
 * an earlier release, with its wire format, unless the case is about that
 * refusal or names a version of its own */
static bool tcp_downgrade(void)
{
    return !ack_local && !ack_tcp_current && 0 == strcmp(ack_version, AC_VERSION);
}
static const char *eff_version(void)
{
    return tcp_downgrade() ? AC_TCP_VERSION : ack_version;
}
static const char *eff_bfrops(void)
{
    /* a wire format the case chose stays - an earlier release has more
     * than one - but not this release's own, which none of them has */
    return (tcp_downgrade() && 0 == strcmp(ack_bfrops, AC_BFROPS)) ? AC_TCP_BFROPS : ack_bfrops;
}

/* send a credential native refuses - a malformed trailer */
static bool ack_badcred = false;

static void report(const char *name, int passed, const char *detail)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s (%s)\n", name, detail);
        ++nfail;
    }
    fflush(stdout);
}

/* ---- the host ---- */

static volatile int nclient_connected = 0;
static volatile int nclient_finalized = 0;
static volatile int ntool_connected = 0;
/* refuse every client connection with this, if set */
static pmix_status_t client_refusal = PMIX_SUCCESS;
/* the identity a tool is given; a tool's own when this is empty */
static pmix_proc_t tool_answer;
/* what the host was last given */
static char host_credtype[64];
static pid_t host_pid = 0;
static pid_t host_reqpid = 0;
/* PMIX_IDENTITY_FROM_KERNEL: 1 for true, 0 for false, -1 when not given */
static int host_kernel_id = -1;
static uint32_t host_uid = (uint32_t) -1;
static uint32_t host_gid = (uint32_t) -1;
static int host_timeout = -1;
/* how many copies of each key the host was last given */
#define NCOUNTED  10
#define NSPACE_AT 4
static int host_nkeys[NCOUNTED];
static const char *const counted_keys[NCOUNTED] = {
    PMIX_USERID, PMIX_GRPID,        PMIX_PROC_PID, PMIX_CRED_TYPE,
    PMIX_NSPACE, PMIX_VERSION_INFO, PMIX_RANK,     PMIX_TIMEOUT,
    PMIX_REQUESTOR_PID, PMIX_IDENTITY_FROM_KERNEL};
/* the real uid and gid the host was last given, and whether every copy had
 * the type its key has */
static uint32_t host_realuid = (uint32_t) -1;
static uint32_t host_realgid = (uint32_t) -1;
static int host_nreal = 0;
static bool host_real_typed = true;
/* whether the host was given a connection token */
static bool host_token = false;
static char host_nspace[PMIX_MAX_NSLEN + 1];
/* the rank the host was last given, and how many copies of each role */
static pmix_rank_t host_rank = PMIX_RANK_UNDEF;
static int host_nlauncher = 0;
static int host_nscheduler = 0;

static void record_info(pmix_info_t info[], size_t ninfo)
{
    size_t n;
    int k;

    memset(host_nkeys, 0, sizeof(host_nkeys));
    host_nspace[0] = '\0';
    host_rank = PMIX_RANK_UNDEF;
    host_nlauncher = 0;
    host_nscheduler = 0;
    host_realuid = (uint32_t) -1;
    host_realgid = (uint32_t) -1;
    host_nreal = 0;
    host_real_typed = true;
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_REALUID) ||
            PMIx_Check_key(info[n].key, PMIX_REALGID)) {
            ++host_nreal;
            if (PMIX_UINT32 != info[n].value.type) {
                host_real_typed = false;
            } else if (PMIx_Check_key(info[n].key, PMIX_REALUID)) {
                host_realuid = info[n].value.data.uint32;
            } else {
                host_realgid = info[n].value.data.uint32;
            }
        }
        if (PMIx_Check_key(info[n].key, PMIX_RANK) && PMIX_PROC_RANK == info[n].value.type) {
            host_rank = info[n].value.data.rank;
        } else if (PMIx_Check_key(info[n].key, PMIX_LAUNCHER) &&
                   PMIX_INFO_TRUE(&info[n])) {
            ++host_nlauncher;
        } else if (PMIx_Check_key(info[n].key, PMIX_SERVER_SCHEDULER) &&
                   PMIX_INFO_TRUE(&info[n])) {
            ++host_nscheduler;
        }
        for (k = 0; k < NCOUNTED; k++) {
            if (PMIx_Check_key(info[n].key, counted_keys[k])) {
                ++host_nkeys[k];
            }
        }
        if (PMIx_Check_key(info[n].key, PMIX_NSPACE) && PMIX_STRING == info[n].value.type) {
            snprintf(host_nspace, sizeof(host_nspace), "%s", info[n].value.data.string);
        }
        if (PMIx_Check_key(info[n].key, PMIX_PTL_TOKEN_KEY)) {
            host_token = true;
        }
        if (PMIx_Check_key(info[n].key, PMIX_CRED_TYPE)) {
            snprintf(host_credtype, sizeof(host_credtype), "%s", info[n].value.data.string);
        } else if (PMIx_Check_key(info[n].key, PMIX_PROC_PID)) {
            host_pid = info[n].value.data.pid;
        } else if (PMIx_Check_key(info[n].key, PMIX_REQUESTOR_PID)) {
            host_reqpid = info[n].value.data.pid;
        } else if (PMIx_Check_key(info[n].key, PMIX_IDENTITY_FROM_KERNEL)) {
            host_kernel_id = (PMIX_BOOL != info[n].value.type) ? -1
                                                               : (info[n].value.data.flag ? 1 : 0);
        } else if (PMIx_Check_key(info[n].key, PMIX_USERID)) {
            host_uid = info[n].value.data.uint32;
        } else if (PMIx_Check_key(info[n].key, PMIX_GRPID)) {
            host_gid = info[n].value.data.uint32;
        } else if (PMIx_Check_key(info[n].key, PMIX_TIMEOUT)) {
            host_timeout = info[n].value.data.integer;
        }
    }
}

/* the live connections of a name - on the progress thread */
static int count_live(const char *nspace, pmix_rank_t rank)
{
    pmix_peer_t *pr;
    int n, count = 0;

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != pr && NULL != pr->info && !pr->finalized && 0 <= pr->sd &&
            pr->info->pname.rank == rank && PMIx_Check_nspace(pr->info->pname.nspace, nspace)) {
            ++count;
        }
    }
    return count;
}

/* the lost-connection events the server raised, and how many live
 * connections had the name the last one named when it was delivered */
static volatile int nlost = 0;
static pmix_proc_t lost_source;
static volatile int live_at_lost = -1;
static void lost_handler(size_t evhdlr_registration_id, pmix_status_t status,
                         const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                         pmix_info_t results[], size_t nresults,
                         pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, status, info, ninfo, results, nresults);
    ++nlost;
    if (NULL != source) {
        lost_source = *source;
        live_at_lost = count_live(source->nspace, source->rank);
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* how the host breaks the contract, if it does */
#define HOST_KEEPS_CONTRACT     0
#define HOST_CALLS_BACK_THEN_ERRS 1
#define HOST_CALLS_BACK_TWICE   2
#define HOST_SUCCEEDS_NO_ID     3
#define HOST_DEFERS             4
#define HOST_GIVES_NO_ID        5
#define HOST_DEFERS_TOOLS       6
static int host_mode = HOST_KEEPS_CONTRACT;
/* the most answers HOST_DEFERS and HOST_DEFERS_TOOLS can hold back */
#define NDEFER 16
/* answers HOST_DEFERS holds back */
static pmix_op_cbfunc_t deferred_cb[NDEFER];
static void *deferred_cbdata[NDEFER];
static int ndeferred = 0;
/* how many answers HOST_DEFERS and HOST_DEFERS_TOOLS hold back: later ones
 * are given at once */
static int max_deferred = 4;
/* tool answers HOST_DEFERS_TOOLS holds back, with the identity each
 * would be given */
static pmix_tool_connection_cbfunc_t deferred_tool_cb[NDEFER];
static void *deferred_tool_cbdata[NDEFER];
static pmix_proc_t deferred_tool_id[NDEFER];
static int ndeferred_tools = 0;
/* run inside tool_connected2, before it answers */
static void (*tool_hook)(void) = NULL;
/* run inside client_connected2, which then accepts through the callback */
static void (*client_hook)(void) = NULL;

static pmix_status_t client_connected2(const pmix_proc_t *proc, void *server_object,
                                       pmix_info_t info[], size_t ninfo,
                                       pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object);

    ++nclient_connected;
    record_info(info, ninfo);
    if (NULL != client_hook) {
        client_hook();
        cbfunc(PMIX_SUCCESS, cbdata);
        return PMIX_SUCCESS;
    }
    if (HOST_CALLS_BACK_THEN_ERRS == host_mode) {
        cbfunc(PMIX_SUCCESS, cbdata);
        return PMIX_ERR_NO_PERMISSIONS;
    }
    if (HOST_CALLS_BACK_TWICE == host_mode) {
        cbfunc(PMIX_SUCCESS, cbdata);
        cbfunc(PMIX_SUCCESS, cbdata);
        return PMIX_SUCCESS;
    }
    if (HOST_DEFERS == host_mode && max_deferred > ndeferred) {
        deferred_cb[ndeferred] = cbfunc;
        deferred_cbdata[ndeferred] = cbdata;
        ++ndeferred;
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != client_refusal) {
        return client_refusal;
    }
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t client_finalized(const pmix_proc_t *proc, void *server_object,
                                      pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object, cbfunc, cbdata);

    ++nclient_finalized;
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_status_t tool_connected2(pmix_info_t *info, size_t ninfo,
                                     pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    size_t n;

    ++ntool_connected;
    record_info(info, ninfo);
    if (HOST_SUCCEEDS_NO_ID == host_mode) {
        return PMIX_OPERATION_SUCCEEDED;
    }
    if (NULL != tool_hook) {
        tool_hook();
    }
    if (HOST_GIVES_NO_ID == host_mode) {
        cbfunc(PMIX_SUCCESS, NULL, cbdata);
        return PMIX_SUCCESS;
    }
    PMIX_LOAD_PROCID(&proc, "accept.assigned", 0);
    for (n = 0; n < ninfo; n++) {
        if (PMIx_Check_key(info[n].key, PMIX_NSPACE)) {
            PMIX_LOAD_NSPACE(proc.nspace, info[n].value.data.string);
        } else if (PMIx_Check_key(info[n].key, PMIX_RANK)) {
            proc.rank = info[n].value.data.rank;
        }
    }
    if ('\0' != tool_answer.nspace[0]) {
        proc = tool_answer;
    }
    if (HOST_DEFERS_TOOLS == host_mode && max_deferred > ndeferred_tools) {
        deferred_tool_cb[ndeferred_tools] = cbfunc;
        deferred_tool_cbdata[ndeferred_tools] = cbdata;
        deferred_tool_id[ndeferred_tools] = proc;
        ++ndeferred_tools;
        return PMIX_SUCCESS;
    }
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
    return PMIX_SUCCESS;
}

static pmix_server_module_t mymodule = {
    .client_connected2 = client_connected2,
    .client_finalized = client_finalized,
    .tool_connected2 = tool_connected2
};

/* the finalize answer held back, for a host that holds it */
static pmix_op_cbfunc_t finalize_cb = NULL;
static void *finalize_cbdata = NULL;
static pmix_status_t client_finalized_deferred(const pmix_proc_t *proc, void *server_object,
                                               pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(proc, server_object);

    ++nclient_finalized;
    finalize_cb = cbfunc;
    finalize_cbdata = cbdata;
    return PMIX_SUCCESS;
}

static pmix_server_module_t finmodule = {
    .client_connected2 = client_connected2,
    .client_finalized = client_finalized_deferred,
    .tool_connected2 = tool_connected2
};

static pmix_server_module_t notoolmodule = {
    .client_connected2 = client_connected2
};

/* ---- the peer ---- */

/* The token start_server's registered rank was prepared with, which every
 * connection naming that rank presents - unless a case says otherwise */
static char *ac_token = NULL;

/* whether start_server leaves its registered rank unprepared */
static bool ac_unprepared = false;
/* start_server registers the client's rank but not its namespace */
static bool ac_no_nspace = false;
/* the processes in the namespace start_server registers */
static int ac_nprocs = 1;

static bool names_ac_rank(const char *nspace, pmix_rank_t rank)
{
    return NULL != ac_token && 0 == strcmp(nspace, AC_NSPACE) && 0 == rank;
}

/* an info blob holding `pid`, and a uid and gid not our own, in the wire
 * format we use */
static bool build_blob_pid(pmix_byte_object_t *out, pid_t pid)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_t info[4];
    uint32_t other = (uint32_t) getuid() + 4242;
    size_t n = 3, k;
    pmix_status_t rc;

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    if (NULL == mod) {
        return false;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    PMIX_INFO_LOAD(&info[0], PMIX_PROC_PID, &pid, PMIX_PID);
    PMIX_INFO_LOAD(&info[1], PMIX_USERID, &other, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[2], PMIX_GRPID, &other, PMIX_UINT32);
    if (NULL != ac_token) {
        PMIX_INFO_LOAD(&info[3], PMIX_PTL_TOKEN_KEY, ac_token, PMIX_STRING);
        n = 4;
    }
    k = n;
    rc = mod->pack(&buf, &n, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        rc = mod->pack(&buf, info, (int32_t) k, PMIX_INFO);
    }
    for (n = 0; n < k; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        return false;
    }
    out->size = buf.bytes_used;
    out->bytes = (char *) malloc(out->size);
    memcpy(out->bytes, buf.base_ptr, out->size);
    PMIX_DESTRUCT(&buf);
    return true;
}

static bool build_blob(pmix_byte_object_t *out)
{
    return build_blob_pid(out, AC_PID);
}

/* an info blob claiming both roles, twice each - PMIX_SERVER_SCHEDULER
 * and PMIX_LAUNCHER, as a tool's caller may pass them to
 * PMIx_tool_attach_to_server - or none, in the wire format we use */
static bool build_blob_roles(pmix_byte_object_t *out, bool roles)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_t info[5];
    pid_t pid = AC_PID;
    size_t n = roles ? 5 : 1, k;
    pmix_status_t rc;

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    if (NULL == mod) {
        return false;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    PMIX_INFO_LOAD(&info[0], PMIX_PROC_PID, &pid, PMIX_PID);
    if (roles) {
        PMIX_INFO_LOAD(&info[1], PMIX_SERVER_SCHEDULER, NULL, PMIX_BOOL);
        PMIX_INFO_LOAD(&info[2], PMIX_LAUNCHER, NULL, PMIX_BOOL);
        PMIX_INFO_LOAD(&info[3], PMIX_SERVER_SCHEDULER, NULL, PMIX_BOOL);
        PMIX_INFO_LOAD(&info[4], PMIX_LAUNCHER, NULL, PMIX_BOOL);
    }
    k = n;
    rc = mod->pack(&buf, &n, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        rc = mod->pack(&buf, info, (int32_t) k, PMIX_INFO);
    }
    for (n = 0; n < k; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        return false;
    }
    out->size = buf.bytes_used;
    out->bytes = (char *) malloc(out->size);
    memcpy(out->bytes, buf.base_ptr, out->size);
    PMIX_DESTRUCT(&buf);
    return true;
}

/* an info blob holding a connection token, in the wire format we use */
static bool build_blob_token(pmix_byte_object_t *out, const char *token)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_t info;
    size_t n = 1;
    pmix_status_t rc;

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    if (NULL == mod) {
        return false;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    PMIX_INFO_LOAD(&info, PMIX_PTL_TOKEN_KEY, token, PMIX_STRING);
    rc = mod->pack(&buf, &n, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        rc = mod->pack(&buf, &info, 1, PMIX_INFO);
    }
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        return false;
    }
    out->size = buf.bytes_used;
    out->bytes = (char *) malloc(out->size);
    memcpy(out->bytes, buf.base_ptr, out->size);
    PMIX_DESTRUCT(&buf);
    return true;
}

/* A tool's info naming, twice each, the identity the server sets itself -
 * with values that are not the tool's. The first pid is not a pid at all,
 * and the two that are differ */
#define NDUPS 21
static bool build_blob_dups(pmix_byte_object_t *out)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_t info[NDUPS];
    uint32_t zero = 0, other = (uint32_t) getgid() + 4242;
    pmix_rank_t rank = 7;
    int tmo = 4242;
    pid_t pid;
    size_t n = NDUPS, k;
    pmix_status_t rc;

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    if (NULL == mod) {
        return false;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    PMIX_INFO_LOAD(&info[0], PMIX_PROC_PID, "not a pid", PMIX_STRING);
    for (k = 1; k < NDUPS; k += 10) {
        pid = (1 == k) ? AC_PID : AC_PID + 1;
        PMIX_INFO_LOAD(&info[k], PMIX_USERID, &zero, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[k + 1], PMIX_GRPID, &other, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[k + 2], PMIX_PROC_PID, &pid, PMIX_PID);
        PMIX_INFO_LOAD(&info[k + 3], PMIX_CRED_TYPE, "other", PMIX_STRING);
        PMIX_INFO_LOAD(&info[k + 4], PMIX_NSPACE, "other.ns", PMIX_STRING);
        PMIX_INFO_LOAD(&info[k + 5], PMIX_VERSION_INFO, "1.0.0", PMIX_STRING);
        PMIX_INFO_LOAD(&info[k + 6], PMIX_RANK, &rank, PMIX_PROC_RANK);
        PMIX_INFO_LOAD(&info[k + 7], PMIX_TIMEOUT, &tmo, PMIX_INT);
        PMIX_INFO_LOAD(&info[k + 8], PMIX_REQUESTOR_PID, &pid, PMIX_PID);
        PMIX_INFO_LOAD(&info[k + 9], PMIX_IDENTITY_FROM_KERNEL, NULL, PMIX_BOOL);
    }
    rc = mod->pack(&buf, &n, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        rc = mod->pack(&buf, info, NDUPS, PMIX_INFO);
    }
    for (k = 0; k < NDUPS; k++) {
        PMIX_INFO_DESTRUCT(&info[k]);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        return false;
    }
    out->size = buf.bytes_used;
    out->bytes = (char *) malloc(out->size);
    memcpy(out->bytes, buf.base_ptr, out->size);
    PMIX_DESTRUCT(&buf);
    return true;
}

/* An info blob whose pid, real uid and real gid are strings - and, with
 * `good`, followed by a copy of each of the right type: AC_PID, 4242 and
 * 4343 */
#define AC_REALUID 4242
#define AC_REALGID 4343
static bool build_blob_types(pmix_byte_object_t *out, bool good)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_info_t info[7];
    uint32_t ruid = AC_REALUID, rgid = AC_REALGID;
    pid_t pid = AC_PID;
    size_t n = 0, k;
    pmix_status_t rc;

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    if (NULL == mod) {
        return false;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    PMIX_INFO_LOAD(&info[n], PMIX_PROC_PID, "not a pid", PMIX_STRING);
    ++n;
    PMIX_INFO_LOAD(&info[n], PMIX_REALUID, "not a uid", PMIX_STRING);
    ++n;
    PMIX_INFO_LOAD(&info[n], PMIX_REALGID, "not a gid", PMIX_STRING);
    ++n;
    if (good) {
        PMIX_INFO_LOAD(&info[n], PMIX_PROC_PID, &pid, PMIX_PID);
        ++n;
        PMIX_INFO_LOAD(&info[n], PMIX_REALUID, &ruid, PMIX_UINT32);
        ++n;
        PMIX_INFO_LOAD(&info[n], PMIX_REALGID, &rgid, PMIX_UINT32);
        ++n;
    }
    if (NULL != ac_token) {
        PMIX_INFO_LOAD(&info[n], PMIX_PTL_TOKEN_KEY, ac_token, PMIX_STRING);
        ++n;
    }
    k = n;
    rc = mod->pack(&buf, &n, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc) {
        rc = mod->pack(&buf, info, (int32_t) k, PMIX_INFO);
    }
    for (n = 0; n < k; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&buf);
        return false;
    }
    out->size = buf.bytes_used;
    out->bytes = (char *) malloc(out->size);
    memcpy(out->bytes, buf.base_ptr, out->size);
    PMIX_DESTRUCT(&buf);
    return true;
}

/* The connect-ack a client (PMIX_SIMPLE_CLIENT), or a tool that brings
 * its own identity (PMIX_TOOL_GIVEN_ID), needs one (PMIX_TOOL_NEEDS_ID) or
 * was launched by a server (PMIX_TOOL_CLIENT), sends. The credential is
 * native's: the effective uid and gid - or, with ack_badcred, a credential
 * too short to hold them, which native refuses as malformed. With
 * `truncate`, the payload stops after the security module's name */
/* a uid for native's credential - and a tool's connect-ack - to claim in
 * place of our own */
#define AC_OWN_UID ((uid_t) -1)
/* A real credential to put in a TCP connect-ack in place of native's
 * synthetic uid/gid bytes - used by the munge-over-TCP case */
static const char *inject_cred = NULL;
static size_t inject_cred_sz = 0;

static uid_t ack_cred_uid = AC_OWN_UID;
/* and a gid in place of our own */
#define AC_OWN_GID ((gid_t) -1)
static gid_t ack_cred_gid = AC_OWN_GID;

/* On the local socket a connect is an offer, the server's choice, and then
 * the credential and info: build_ack_as_given returns the offer and keeps
 * the credential message here, which open_ack sends once the server has
 * chosen */
static char *local_cred = NULL;
static size_t local_cred_sz = 0;

static char *build_local(uint8_t flag, const char *nspace, pmix_rank_t rank, const char *psec,
                         const char *credbytes, size_t credlen,
                         const pmix_byte_object_t *blob, size_t *sz)
{
    pmix_ptl_hdr_t hdr;
    pmix_proc_t proc;
    char *msg;
    size_t csize, payload;
    uint8_t bftype = PMIX_BFROP_BUFFER_NON_DESC, one = 1, ngds;
    bool named = (PMIX_TOOL_NEEDS_ID != flag && PMIX_LAUNCHER_NEEDS_ID != flag);
    /* ack_gds may list several, comma-separated: each is offered */
    char **gdss = PMIx_Argv_split(ack_gds, ',');
    int g;

    PMIX_LOAD_PROCID(&proc, nspace, rank);
    payload = strlen(eff_version()) + 1 + 1;
    if (named) {
        payload += strlen(proc.nspace) + 1 + sizeof(uint32_t);
    }
    payload += 1 + strlen(psec) + 1 + 1 + strlen(eff_bfrops()) + 1 + 1 + 1;
    ngds = (uint8_t) PMIx_Argv_count(gdss);
    for (g = 0; g < ngds; g++) {
        payload += strlen(gdss[g]) + 1;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = -1;
    hdr.tag = UINT32_MAX;
    hdr.nbytes = (uint32_t) payload;
    *sz = sizeof(hdr) + payload;
    msg = (char *) calloc(1, *sz);
    memcpy(msg, &hdr, sizeof(hdr));
    csize = sizeof(hdr);
    PMIX_PTL_PUT_STRING(eff_version());
    PMIX_PTL_PUT_U8(flag);
    if (named) {
        PMIX_PTL_PUT_PROCID(proc);
    }
    PMIX_PTL_PUT_U8(one);
    PMIX_PTL_PUT_STRING(psec);
    PMIX_PTL_PUT_U8(one);
    PMIX_PTL_PUT_STRING(eff_bfrops());
    PMIX_PTL_PUT_U8(bftype);
    PMIX_PTL_PUT_U8(ngds);
    for (g = 0; g < ngds; g++) {
        PMIX_PTL_PUT_STRING(gdss[g]);
    }
    PMIx_Argv_free(gdss);

    {
        char *offer = msg;

        payload = sizeof(uint32_t) + credlen + ((NULL == blob) ? 0 : blob->size);
        hdr.nbytes = (uint32_t) payload;
        free(local_cred);
        local_cred_sz = sizeof(hdr) + payload;
        local_cred = msg = (char *) calloc(1, local_cred_sz);
        memcpy(msg, &hdr, sizeof(hdr));
        csize = sizeof(hdr);
        PMIX_PTL_PUT_U32(credlen);
        PMIX_PTL_PUT_BLOB(credbytes, credlen);
        if (NULL != blob) {
            PMIX_PTL_PUT_BLOB(blob->bytes, blob->size);
        }
        return offer;
    }
}

static char *build_ack_as_given(uint8_t flag, const char *nspace, pmix_rank_t rank,
                                const char *psec, const pmix_byte_object_t *blob, bool truncate,
                                size_t *sz)
{
    pmix_ptl_hdr_t hdr;
    pmix_proc_t proc;
    char credbytes[sizeof(uid_t) + sizeof(gid_t)];
    const char *cred = credbytes;
    size_t credlen = ack_badcred ? sizeof(uid_t) - 1 : sizeof(credbytes);
    uid_t euid = (AC_OWN_UID != ack_cred_uid) ? ack_cred_uid : geteuid();
    uid_t ruid = (AC_OWN_UID != ack_cred_uid) ? ack_cred_uid : getuid();
    gid_t egid = (AC_OWN_GID != ack_cred_gid) ? ack_cred_gid : getegid();
    gid_t rgid = (AC_OWN_GID != ack_cred_gid) ? ack_cred_gid : getgid();
    char *msg;
    size_t csize, payload;
    uint8_t bftype = ack_bftype;

    memcpy(credbytes, &euid, sizeof(uid_t));
    memcpy(credbytes + sizeof(uid_t), &egid, sizeof(gid_t));
    if (NULL != inject_cred) {
        cred = inject_cred;
        credlen = inject_cred_sz;
    }

    if (ack_local && !truncate) {
        (void) ruid;
        (void) rgid;
        return build_local(flag, nspace, rank, psec, cred, credlen, blob, sz);
    }

    PMIX_LOAD_PROCID(&proc, nspace, rank);
    payload = strlen(psec) + 1;
    if (!truncate) {
        payload += sizeof(uint32_t) + credlen + 1;
        if (PMIX_SIMPLE_CLIENT != flag) {
            payload += 2 * sizeof(uint32_t);
        }
        if (PMIX_TOOL_NEEDS_ID != flag) {
            payload += strlen(proc.nspace) + 1 + sizeof(uint32_t);
        }
        payload += strlen(eff_version()) + 1 + strlen(eff_bfrops()) + 1 + 1 + strlen(ack_gds) + 1;
        if (NULL != blob) {
            payload += blob->size;
        }
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = -1;
    hdr.tag = UINT32_MAX;
    hdr.nbytes = (uint32_t) payload;

    *sz = sizeof(hdr) + payload;
    msg = (char *) calloc(1, *sz);
    memcpy(msg, &hdr, sizeof(hdr));
    csize = sizeof(hdr);

    PMIX_PTL_PUT_STRING(psec);
    if (truncate) {
        return msg;
    }
    PMIX_PTL_PUT_U32(credlen);
    PMIX_PTL_PUT_BLOB(cred, credlen);
    PMIX_PTL_PUT_U8(flag);
    if (PMIX_SIMPLE_CLIENT != flag) {
        PMIX_PTL_PUT_U32(ruid);
        PMIX_PTL_PUT_U32(rgid);
    }
    if (PMIX_TOOL_NEEDS_ID != flag) {
        PMIX_PTL_PUT_PROCID(proc);
    }
    PMIX_PTL_PUT_STRING(eff_version());
    PMIX_PTL_PUT_STRING(eff_bfrops());
    PMIX_PTL_PUT_U8(bftype);
    PMIX_PTL_PUT_STRING(ack_gds);
    if (NULL != blob) {
        PMIX_PTL_PUT_BLOB(blob->bytes, blob->size);
    }
    return msg;
}

/* The same, with the registered rank's token for an ack naming it that
 * carries no blob of its own */
static char *build_ack(uint8_t flag, const char *nspace, pmix_rank_t rank, const char *psec,
                       const pmix_byte_object_t *blob, bool truncate, size_t *sz)
{
    pmix_byte_object_t tblob = {NULL, 0};
    char *msg;

    if (NULL == blob && !truncate && PMIX_TOOL_NEEDS_ID != flag && names_ac_rank(nspace, rank) &&
        build_blob_token(&tblob, ac_token)) {
        blob = &tblob;
    }
    msg = build_ack_as_given(flag, nspace, rank, psec, blob, truncate, sz);
    free(tblob.bytes);
    return msg;
}

static bool read_u32(int sd, uint32_t *u32)
{
    size_t got = 0;
    ssize_t rd;

    while (got < sizeof(*u32)) {
        rd = read(sd, (char *) u32 + got, sizeof(*u32) - got);
        if (0 >= rd) {
            return false;
        }
        got += (size_t) rd;
    }
    *u32 = ntohl(*u32);
    return true;
}

/* connect to the server, leaving the socket in *sdp */

static bool connect_local(int *sdp)
{
    struct sockaddr_un sa;
    struct timeval tv = {10, 0};
    char *p;
    int sd;

    if (NULL == pmix_ptl_base.local_listener.uri ||
        NULL == (p = strstr(pmix_ptl_base.local_listener.uri, "usock://"))) {
        return false;
    }
    p += strlen("usock://");
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", p);
    sd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > sd || 0 != connect(sd, (struct sockaddr *) &sa, sizeof(sa))) {
        return false;
    }
    setsockopt(sd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    *sdp = sd;
    return true;
}

static bool connect_server(int *sdp)
{
    struct sockaddr_in sa;
    struct timeval tv = {10, 0};
    char *p;
    int sd;

    if (ack_local) {
        return connect_local(sdp);
    }
    if (NULL == pmix_ptl_base.listener.uri ||
        NULL == (p = strrchr(pmix_ptl_base.listener.uri, ':'))) {
        return false;
    }
    sd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(atoi(p + 1));
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (0 > sd || 0 != connect(sd, (struct sockaddr *) &sa, sizeof(sa))) {
        return false;
    }
    setsockopt(sd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    *sdp = sd;
    return true;
}

/* connect and send the ack, leaving the socket in *sdp. On the local
 * socket that is the offer: a refusal of it is left for the caller to
 * read, and the server's choice is read here and answered with the
 * credential message */
static bool open_ack(char *msg, size_t sz, int *sdp)
{
    uint32_t u32;
    char choice[512];
    ssize_t rd;
    size_t got = 0;
    bool ok;

    if (!connect_server(sdp) || (ssize_t) sz != write(*sdp, msg, sz)) {
        return false;
    }
    if (!ack_local || NULL == local_cred) {
        return true;
    }
    ok = true;
    do {
        rd = recv(*sdp, &u32, sizeof(u32), MSG_PEEK | MSG_WAITALL);
    } while (0 > rd && EINTR == errno);
    if ((ssize_t) sizeof(u32) == rd && PMIX_SUCCESS == (pmix_status_t) ntohl(u32)) {
        ok = read_u32(*sdp, &u32) && read_u32(*sdp, &u32) && u32 <= sizeof(choice);
        while (ok && got < u32) {
            rd = read(*sdp, choice + got, u32 - got);
            ok = (0 < rd);
            if (ok) {
                got += (size_t) rd;
            }
        }
        ok = ok && (ssize_t) local_cred_sz == write(*sdp, local_cred, local_cred_sz);
    }
    free(local_cred);
    local_cred = NULL;
    local_cred_sz = 0;
    return ok;
}

/* connect, send the ack, and return the first reply: PMIX_ERR_UNREACH if
 * the connection was closed without one */
static pmix_status_t send_ack(char *msg, size_t sz, int *sdp)
{
    uint32_t reply;

    if (!open_ack(msg, sz, sdp)) {
        return PMIX_ERROR;
    }
    if (!read_u32(*sdp, &reply)) {
        return PMIX_ERR_UNREACH;
    }
    return (pmix_status_t) reply;
}

/* the rest of what a tool that brought its own identity reads after its
 * first status: the server's nspace and rank, then the final status */
static pmix_status_t tool_replies(int sd)
{
    char nspace[PMIX_MAX_NSLEN + 1];
    size_t got = 0;
    ssize_t rd;
    uint32_t u32;

    while (got < sizeof(nspace)) {
        rd = read(sd, nspace + got, sizeof(nspace) - got);
        if (0 >= rd) {
            return PMIX_ERR_UNREACH;
        }
        got += (size_t) rd;
    }
    if (!read_u32(sd, &u32) || !read_u32(sd, &u32)) {
        return PMIX_ERR_UNREACH;
    }
    return (pmix_status_t) u32;
}

/* Send PMIX_FINALIZE_CMD on an accepted client connection, as the client
 * library does */
static bool send_finalize_request(int sd, uint32_t index)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_cmd_t cmd = PMIX_FINALIZE_CMD;
    pmix_ptl_hdr_t hdr;
    bool ok;

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    if (NULL == mod || PMIX_SUCCESS != mod->pack(&buf, &cmd, 1, PMIX_COMMAND)) {
        PMIX_DESTRUCT(&buf);
        return false;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = htonl(index);
    hdr.tag = htonl(PMIX_PTL_TAG_DYNAMIC + 1);
    hdr.nbytes = htonl((uint32_t) buf.bytes_used);
    ok = (ssize_t) sizeof(hdr) == write(sd, &hdr, sizeof(hdr)) &&
         (ssize_t) buf.bytes_used == write(sd, buf.base_ptr, buf.bytes_used);
    PMIX_DESTRUCT(&buf);
    return ok;
}

/* ... and wait for the server's reply */
static bool send_finalize(int sd, uint32_t index)
{
    pmix_ptl_hdr_t hdr;
    char *reply;
    size_t got;
    ssize_t rd;

    if (!send_finalize_request(sd, index)) {
        return false;
    }
    /* the reply: a header, and what it says follows */
    for (got = 0; got < sizeof(hdr); got += (size_t) rd) {
        rd = read(sd, (char *) &hdr + got, sizeof(hdr) - got);
        if (0 >= rd) {
            return false;
        }
    }
    hdr.nbytes = ntohl(hdr.nbytes);
    reply = (char *) malloc(hdr.nbytes + 1);
    for (got = 0; got < hdr.nbytes; got += (size_t) rd) {
        rd = read(sd, reply + got, hdr.nbytes - got);
        if (0 >= rd) {
            free(reply);
            return false;
        }
    }
    free(reply);
    return true;
}

/* ---- the server ---- */

/* Wait until cond holds, for up to five seconds. What follows checks it,
 * so running out of time is not reported here. For what a case expects to
 * happen on a thread other than the server's progress thread: that it has
 * not happened yet, on a busy machine, is not a failure */
#define WAIT_FOR(cond)                                                                  \
    do {                                                                                \
        int wait_n;                                                                     \
        for (wait_n = 0; wait_n < 500 && !(cond); wait_n++) {                           \
            usleep(10000);                                                              \
        }                                                                               \
    } while (0)

/* Let the server catch up with what it has been sent: give it usec, and
 * then have its progress thread go round its event loop a number of times.
 * On a busy machine the time alone may pass without that thread running.
 * Not for use while the progress thread is held */
#define SETTLE_TURNS 20
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
} settle_t;
static void settle_cb(int sd, short args, void *cbdata)
{
    settle_t *st = (settle_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(st);
    PMIX_WAKEUP_THREAD(&st->lock);
}
static void settle(unsigned int usec)
{
    settle_t *st;
    int n;

    usleep(usec);
    st = (settle_t *) calloc(1, sizeof(*st));
    if (NULL == st) {
        return;
    }
    for (n = 0; n < SETTLE_TURNS; n++) {
        PMIX_CONSTRUCT_LOCK(&st->lock);
        PMIX_THREADSHIFT(st, settle_cb);
        PMIX_WAIT_THREAD(&st->lock);
        PMIX_DESTRUCT_LOCK(&st->lock);
    }
    free(st);
}

/* The server's end of the TCP connection whose other end is sd: the server
 * is in this process. -1 if there is none */
static int server_end(int sd)
{
    struct sockaddr_in me, peer;
    socklen_t len = sizeof(me);
    int fd;

    if (0 != getsockname(sd, (struct sockaddr *) &me, &len) || AF_INET != me.sin_family) {
        return -1;
    }
    for (fd = 0; fd < 1024; fd++) {
        len = sizeof(peer);
        if (0 == getpeername(fd, (struct sockaddr *) &peer, &len) &&
            AF_INET == peer.sin_family && me.sin_port == peer.sin_port &&
            me.sin_addr.s_addr == peer.sin_addr.s_addr) {
            return fd;
        }
    }
    return -1;
}

static pmix_namespace_t *find_ns(const char *name)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strcmp(ns->nspace, name)) {
            return ns;
        }
    }
    return NULL;
}

/* start the server without tool support */
static bool no_tool_support = false;
/* start the server taking tools of other users */
static bool allow_foreign = false;
/* start the server naming this user to it as PMIX_USERID */
static uid_t host_userid = (uid_t) -1;
/* start the server in a system role - PMIX_SERVER_SCHEDULER or
 * PMIX_SERVER_SYS_CONTROLLER - its file in the scratch tmpdir */
static const char *system_role = NULL;
/* pass no PMIX_SERVER_TOOL_SUPPORT at all */
static bool omit_tool_support = false;
/* The servers here exit without finalizing, which leaves their socket
 * directories and rendezvous files behind: give them a directory of their
 * own, removed when the test ends */
static char scratch[256];

static void env_token(const char *full);

static pmix_status_t start_server(pmix_server_module_t *module, bool client, uid_t uid)
{
    pmix_status_t rc;
    pmix_proc_t proc;
    pmix_nspace_t ns;
    char **env = NULL, *token;

    {
        /* tools connect here, which a server takes only with tool support -
         * unless a case asks for a server without it */
        pmix_info_t tsinfo[5];
        bool tsflag = !no_tool_support;
        uint32_t u32 = (uint32_t) host_userid;
        size_t ntsinfo = 0;

        if (!omit_tool_support) {
            PMIX_INFO_LOAD(&tsinfo[ntsinfo], PMIX_SERVER_TOOL_SUPPORT, &tsflag, PMIX_BOOL);
            ++ntsinfo;
        }
        PMIX_INFO_LOAD(&tsinfo[ntsinfo], PMIX_SERVER_ALLOW_FOREIGN_TOOLS, &allow_foreign,
                       PMIX_BOOL);
        ++ntsinfo;
        if ((uid_t) -1 != host_userid) {
            PMIX_INFO_LOAD(&tsinfo[ntsinfo], PMIX_USERID, &u32, PMIX_UINT32);
            ++ntsinfo;
        }
        if (NULL != system_role) {
            /* the system tmpdir named, so a server run as root does not
             * write in /run/pmix */
            PMIX_INFO_LOAD(&tsinfo[ntsinfo], system_role, NULL, PMIX_BOOL);
            ++ntsinfo;
            PMIX_INFO_LOAD(&tsinfo[ntsinfo], PMIX_SYSTEM_TMPDIR, scratch, PMIX_STRING);
            ++ntsinfo;
        }
        rc = PMIx_server_init(module, tsinfo, ntsinfo);
        while (0 < ntsinfo) {
            --ntsinfo;
            PMIX_INFO_DESTRUCT(&tsinfo[ntsinfo]);
        }
    }
    if (PMIX_SUCCESS != rc || !client) {
        return rc;
    }
    PMIX_LOAD_NSPACE(ns, AC_NSPACE);
    if (!ac_no_nspace) {
        rc = PMIx_server_register_nspace(ns, ac_nprocs, js_info(ac_nprocs), 1, NULL, NULL);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            return rc;
        }
    }
    PMIX_LOAD_PROCID(&proc, AC_NSPACE, 0);
    rc = PMIx_server_register_client(&proc, uid, getgid(), NULL, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc || ac_unprepared) {
        return rc;
    }
    /* and prepared, as a host does before it starts the process */
    rc = PMIx_server_setup_fork(&proc, &env);
    if (PMIX_SUCCESS == rc) {
        token = pmix_getenv(PMIX_PTL_TOKEN_ENV, env);
        if (NULL == token || NULL == strrchr(token, ';')) {
            rc = PMIX_ERROR;
        } else {
            ac_token = strdup(strrchr(token, ';') + 1);
            env_token(token);
        }
    }
    PMIx_Argv_free(env);
    return rc;
}

/* A peer of an earlier release presents no token: the server reads it
 * from the environment of the process holding the connection, which for a
 * connect-ack sent from this test is this process. Put `full` - a
 * PMIX_PTL_TOKEN_ENV value - there, or take it away for NULL */
static void env_token(const char *full)
{
#if PMIX_ENABLE_LEGACY_CLIENTS
    pmix_util_proc_getenv_test_current = true;
    if (NULL == full) {
        unsetenv(PMIX_PTL_TOKEN_ENV);
    } else {
        setenv(PMIX_PTL_TOKEN_ENV, full, 1);
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(full);
#endif
}

/* ---- the cases, each in a server of its own ---- */

static int expect_status(const char *what, pmix_status_t got, pmix_status_t want)
{
    if (got != want) {
        fprintf(stdout, "    %s: read %s, expected %s\n", what, PMIx_Error_string(got),
                PMIx_Error_string(want));
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

static int case_unknown_nspace(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("unregistered namespace", reply, PMIX_ERR_INVALID_CRED);
}

static int case_unknown_rank(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 7, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("unregistered rank", reply, PMIX_ERR_INVALID_CRED);
}

/* the rank is registered and prepared, so the client presents a valid
 * token - but the host never registered the rank's namespace */
static int case_nspace_not_registered(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    ac_no_nspace = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("namespace not registered", reply, PMIX_ERR_INVALID_CRED);
}

static int case_unknown_psec(bool tool)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(tool ? PMIX_TOOL_NEEDS_ID : PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "nosuchsec",
                    NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("unavailable security module", reply, PMIX_ERR_NOT_SUPPORTED);
}

static int case_truncated(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, true, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("connect-ack cut short", reply, PMIX_ERR_BAD_PARAM);
}

static int case_host_refuses(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    client_refusal = PMIX_ERR_NO_PERMISSIONS;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("the host refused", reply, PMIX_ERR_NO_PERMISSIONS);
}

static int case_tool_no_upcall(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&notoolmodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("no host to give a tool an identity", reply, PMIX_ERR_NOT_SUPPORTED);
}

/* a client the host refuses leaves its namespace and rank as they were */
static int case_refused_changes_nothing(void)
{
    pmix_byte_object_t blob;
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    client_refusal = PMIX_ERR_NO_PERMISSIONS;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    settle(200000);
    if (PMIX_ERR_NO_PERMISSIONS != reply || 1 != nclient_connected) {
        fprintf(stdout, "    the host was not the one to refuse: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    ns = find_ns(AC_NSPACE);
    if (NULL == ns) {
        return CHILD_SETUP;
    }
    info = (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
    if (NULL != ns->compat.bfrops || NULL != ns->compat.gds || NULL != ns->compat.psec ||
        0 != ns->version.major || ns->version_stored) {
        fprintf(stdout, "    the namespace took the refused peer's settings\n");
        return CHILD_FAIL;
    }
    if (AC_PID == info->pid || 0 != info->proc_cnt || -1 != info->peerid) {
        fprintf(stdout, "    the rank took the refused peer's details\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A refused second connection leaves the rank on its live one. It used
 * to reset the rank's peer to -1. A second connection is now refused
 * before the host is asked */
static int case_refused_second(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, live;
    uint32_t index;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    if (PMIX_SUCCESS != reply || !read_u32(sd1, &index)) {
        free(msg);
        fprintf(stdout, "    the first connection was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    live = (int) index;
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    settle(200000);
    if (PMIX_SUCCESS == reply) {
        fprintf(stdout, "    the second connection was accepted\n");
        return CHILD_FAIL;
    }
    if (1 != nclient_connected) {
        fprintf(stdout, "    the host was asked about a second connection\n");
        return CHILD_FAIL;
    }
    ns = find_ns(AC_NSPACE);
    if (NULL == ns) {
        return CHILD_SETUP;
    }
    info = (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
    if (live != info->peerid || 1 != info->proc_cnt) {
        fprintf(stdout, "    the rank points at %d (count %d) - its live connection is %d\n",
                info->peerid, info->proc_cnt, live);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a tool joining a known namespace, whose host names it otherwise,
 * neither renames the namespace nor duplicates a rank */
static int case_tool_joins(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, n0 = 0, n1 = 0, nother = 0;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    free(msg);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != (reply = tool_replies(sd1))) {
        fprintf(stdout, "    the first tool was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    PMIX_LOAD_PROCID(&tool_answer, AC_OTHERNS, 9);
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 1, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != (reply = tool_replies(sd2))) {
        fprintf(stdout, "    the second tool was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    ns = find_ns(AC_TOOLNS);
    if (NULL == ns) {
        fprintf(stdout, "    the tools' namespace is gone - renamed?\n");
        return CHILD_FAIL;
    }
    PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
        if (0 == info->pname.rank) {
            ++n0;
        } else if (1 == info->pname.rank) {
            ++n1;
        } else {
            ++nother;
        }
    }
    if (1 != n0 || 1 != n1 || 0 != nother || NULL != find_ns(AC_OTHERNS)) {
        fprintf(stdout, "    rank entries: %d for rank 0, %d for rank 1, %d others%s\n", n0, n1,
                nother, (NULL != find_ns(AC_OTHERNS)) ? "; the host's name was used" : "");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A tool joining a rank that already has a connection. `how`: 0, a
 * second tool naming the rank a live tool holds; 1, a tool the host
 * launched naming a client rank that is connected; 2, a tool the host
 * launched taking its registered rank first, and then a client for the
 * same rank; 3, as 1, with the client using an older wire format than
 * the tool - the tool is told its rank is taken, not that its format
 * does not fit. The second connection is refused each time, before the
 * host is asked about it */
static int case_tool_second(int how)
{
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    uint32_t index;
    pmix_status_t reply;
    int asked;

    if (PMIX_SUCCESS != start_server(&mymodule, 0 != how, getuid())) {
        return CHILD_SETUP;
    }
    if (0 == how) {
        msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    } else if (1 == how || 3 == how) {
        if (3 == how) {
            ack_bfrops = "v51";
        }
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
        ack_bfrops = AC_BFROPS;
    } else {
        msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    }
    reply = send_ack(msg, sz, &sd1);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = (1 == how || 3 == how) ? (read_u32(sd1, &index) ? PMIX_SUCCESS : PMIX_ERR_UNREACH)
                                       : tool_replies(sd1);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the first connection was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    asked = ntool_connected + nclient_connected;
    if (0 == how) {
        msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    } else if (1 == how || 3 == how) {
        msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    } else {
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    }
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (asked != ntool_connected + nclient_connected) {
        fprintf(stdout, "    the host was asked about the second connection\n");
        return CHILD_FAIL;
    }
    return expect_status("the second connection", reply, PMIX_ERR_EXISTS);
}
static int run_tool_second_tool(void)
{
    return case_tool_second(0);
}
static int run_tool_second_client(void)
{
    return case_tool_second(1);
}
static int run_client_second_tool(void)
{
    return case_tool_second(2);
}
static int run_tool_second_client_format(void)
{
    return case_tool_second(3);
}

/* A client or tool on the local transport is the kernel's uid, gid and pid
 * - not the uid, gid and pid its connect request names, nor the pid its
 * library sent */
static int case_local_identity(bool tool)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;
    uint32_t index;
    pmix_status_t reply;

    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    if (tool) {
        msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", &blob, false, &sz);
    } else {
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    }
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS == reply) {
        reply = tool ? tool_replies(sd) : (read_u32(sd, &index) ? PMIX_SUCCESS : PMIX_ERR_UNREACH);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the %s was refused: %s\n", tool ? "tool" : "client",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    if ((uint32_t) getuid() != host_uid || (uint32_t) getgid() != host_gid ||
        getpid() != host_pid || getpid() != host_reqpid || 1 != host_kernel_id) {
        fprintf(stdout,
                "    the host was given uid %u gid %u pid %d requester pid %d from kernel %d\n",
                host_uid, host_gid, (int) host_pid, (int) host_reqpid, host_kernel_id);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
/* A client on the local transport whose credential claims the uid its
 * rank was registered with - another user's - is that other user in
 * nothing but its claim, and is refused */
static int case_local_claim(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    ack_local = true;
    ack_cred_uid = getuid() + 4242;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid() + 4242)) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != nclient_connected) {
        fprintf(stdout, "    the host was asked about the client\n");
        return CHILD_FAIL;
    }
    return expect_status("a local client claiming another user's uid", reply,
                         PMIX_ERR_INVALID_CRED);
}

/* A client on the local transport, with munge, whose rank was registered
 * as uid AC_MUNGE_UID, presenting the rank's token and a munge credential
 * a process of that uid encoded - the kernel names this process's uid for
 * the connection - is refused PMIX_ERR_INVALID_CRED before the host is
 * asked. Runs as root, with a live munged */
#define AC_MUNGE_UID ((uid_t) 4242)
static int case_local_munge_other(void)
{
    pmix_psec_module_t *mod;
    pmix_byte_object_t cred, tblob = {NULL, 0};
    pmix_peer_t *peer;
    pmix_info_t dir;
    uint32_t server_uid = 0;
    char buf[4096], *msg;
    size_t got = 0, sz;
    ssize_t rd;
    int pfd[2], status, sd = -1;
    pid_t pid;
    pmix_status_t reply;

    if (0 != geteuid()) {
        fprintf(stdout, "    SKIP: needs root\n");
        return CHILD_PASS;
    }
    setenv("PMIX_MCA_psec", "munge,native", 1);
    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, AC_MUNGE_UID)) {
        return CHILD_SETUP;
    }
    mod = pmix_psec_base_assign_module("munge");
    if (NULL == mod || 0 != strcmp(mod->name, "munge")) {
        fprintf(stdout, "    SKIP: munge is not active\n");
        return CHILD_PASS;
    }
    /* the credential, from a process of the rank's uid */
    if (0 != pipe(pfd)) {
        return CHILD_SETUP;
    }
    fflush(stdout);
    pid = fork();
    if (0 > pid) {
        return CHILD_SETUP;
    }
    if (0 == pid) {
        close(pfd[0]);
        if (0 != setuid(AC_MUNGE_UID)) {
            _exit(CHILD_SETUP);
        }
        PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
        peer = PMIX_NEW(pmix_peer_t);
        peer->protocol = PMIX_PROTOCOL_V2;
        PMIX_INFO_LOAD(&dir, PMIX_PSEC_SERVER_UID, &server_uid, PMIX_UINT32);
        if (PMIX_SUCCESS != mod->create_cred((struct pmix_peer_t *) peer, &dir, 1, NULL, NULL,
                                             &cred) ||
            (ssize_t) cred.size != write(pfd[1], cred.bytes, cred.size)) {
            _exit(CHILD_SETUP);
        }
        _exit(CHILD_PASS);
    }
    close(pfd[1]);
    while (got < sizeof(buf) && 0 < (rd = read(pfd[0], buf + got, sizeof(buf) - got))) {
        got += (size_t) rd;
    }
    close(pfd[0]);
    if (pid != waitpid(pid, &status, 0) || !WIFEXITED(status) ||
        CHILD_PASS != WEXITSTATUS(status) || 0 == got || !build_blob_token(&tblob, ac_token)) {
        return CHILD_SETUP;
    }
    msg = build_local(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "munge", buf, got, &tblob, &sz);
    free(tblob.bytes);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != nclient_connected) {
        fprintf(stdout, "    the host was asked about the client\n");
        return CHILD_FAIL;
    }
    return expect_status("a local client with another uid's munge credential", reply,
                         PMIX_ERR_INVALID_CRED);
}

/* The same credential presented over TCP by a process that is not its
 * owner is refused. A munge credential carries no tie to the connection it
 * arrives on, so over TCP the server requires the credential's uid to be
 * the owner the kernel names for the connection, as the native module
 * already does. Here the credential is made as AC_MUNGE_UID (the rank's
 * registered uid, so it passes the claim comparison) but the connection is
 * owned by this process (root), so the owner check refuses it. Needs
 * legacy clients, munge and root. */
static int case_tcp_munge_other(void)
{
#if !PMIX_ENABLE_LEGACY_CLIENTS
    fprintf(stdout, "    SKIP: needs legacy clients\n");
    return CHILD_PASS;
#else
    pmix_psec_module_t *mod;
    pmix_byte_object_t cred;
    pmix_peer_t *peer;
    pmix_info_t dir;
    uint32_t server_uid = 0;
    char buf[4096], *msg;
    size_t got = 0, sz;
    ssize_t rd;
    int pfd[2], status, sd = -1;
    pid_t pid;
    pmix_status_t reply;

    if (0 != geteuid()) {
        fprintf(stdout, "    SKIP: needs root\n");
        return CHILD_PASS;
    }
    setenv("PMIX_MCA_psec", "munge,native", 1);
    setenv("PMIX_MCA_ptl_base_legacy_clients", "1", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, true, AC_MUNGE_UID)) {
        return CHILD_SETUP;
    }
    mod = pmix_psec_base_assign_module("munge");
    if (NULL == mod || 0 != strcmp(mod->name, "munge")) {
        fprintf(stdout, "    SKIP: munge is not active\n");
        return CHILD_PASS;
    }
    if (0 != pipe(pfd)) {
        return CHILD_SETUP;
    }
    fflush(stdout);
    pid = fork();
    if (0 > pid) {
        return CHILD_SETUP;
    }
    if (0 == pid) {
        close(pfd[0]);
        if (0 != setuid(AC_MUNGE_UID)) {
            _exit(CHILD_SETUP);
        }
        PMIX_BYTE_OBJECT_CONSTRUCT(&cred);
        peer = PMIX_NEW(pmix_peer_t);
        peer->protocol = PMIX_PROTOCOL_V2;
        PMIX_INFO_LOAD(&dir, PMIX_PSEC_SERVER_UID, &server_uid, PMIX_UINT32);
        if (PMIX_SUCCESS != mod->create_cred((struct pmix_peer_t *) peer, &dir, 1, NULL, NULL,
                                             &cred) ||
            (ssize_t) cred.size != write(pfd[1], cred.bytes, cred.size)) {
            _exit(CHILD_SETUP);
        }
        _exit(CHILD_PASS);
    }
    close(pfd[1]);
    while (got < sizeof(buf) && 0 < (rd = read(pfd[0], buf + got, sizeof(buf) - got))) {
        got += (size_t) rd;
    }
    close(pfd[0]);
    if (pid != waitpid(pid, &status, 0) || !WIFEXITED(status) ||
        CHILD_PASS != WEXITSTATUS(status) || 0 == got) {
        return CHILD_SETUP;
    }
    /* a pre-v7 client over TCP (ack_local stays false) */
    ack_version = "5.0.11";
    ack_bfrops = "v41";
    inject_cred = buf;
    inject_cred_sz = got;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "munge", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    inject_cred = NULL;
    inject_cred_sz = 0;
    if (0 <= sd) {
        close(sd);
    }
    if (0 != nclient_connected) {
        fprintf(stdout, "    the host was asked about the client\n");
        return CHILD_FAIL;
    }
    return expect_status("a TCP client presenting another process's munge credential", reply,
                         PMIX_ERR_INVALID_CRED);
#endif
}

static int run_local_identity_client(void)
{
    return case_local_identity(false);
}
static int run_local_identity_tool(void)
{
    return case_local_identity(true);
}

/* ---- the local socket's offer and the server's choice ---- */

/* An offer of the given lists for nspace:rank (a client), sent on the
 * local socket. Returns the first status; on success the choice's names -
 * security, wire format, datastore - and buffer type are put in the
 * caller's buffers */
/* copy one name of a choice into a 65-byte buffer, returning how far
 * along the choice the next one starts */
static size_t choice_name(char *dst, const char *src)
{
    size_t l = strlen(src);

    memcpy(dst, src, (64 < l) ? 64 : l);
    dst[(64 < l) ? 64 : l] = '\0';
    return l + 1;
}

/* the process an offer names */
static const char *offer_nspace = AC_NSPACE;
static pmix_rank_t offer_rank = 0;

static pmix_status_t offer_raw(const char *version, const char *const psecs[], int npsec,
                               const char *const bfrops[], int nbf, uint8_t bt,
                               const char *const gdss[], int ngds, char *cpsec, char *cbf,
                               uint8_t *cbt, char *cgds)
{
    pmix_ptl_hdr_t hdr;
    pmix_proc_t proc;
    char *msg, body[512];
    size_t csize, sz;
    uint8_t flag = PMIX_SIMPLE_CLIENT, n;
    uint32_t u32;
    int sd = -1, i;
    ssize_t rd;
    size_t got = 0;

    PMIX_LOAD_PROCID(&proc, offer_nspace, offer_rank);
    msg = (char *) calloc(1, 8192);
    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = -1;
    hdr.tag = UINT32_MAX;
    csize = sizeof(hdr);
    PMIX_PTL_PUT_STRING(version);
    PMIX_PTL_PUT_U8(flag);
    PMIX_PTL_PUT_PROCID(proc);
    n = (uint8_t) npsec;
    PMIX_PTL_PUT_U8(n);
    for (i = 0; i < npsec; i++) {
        PMIX_PTL_PUT_STRING(psecs[i]);
    }
    n = (uint8_t) nbf;
    PMIX_PTL_PUT_U8(n);
    for (i = 0; i < nbf; i++) {
        PMIX_PTL_PUT_STRING(bfrops[i]);
    }
    PMIX_PTL_PUT_U8(bt);
    n = (uint8_t) ngds;
    PMIX_PTL_PUT_U8(n);
    for (i = 0; i < ngds; i++) {
        PMIX_PTL_PUT_STRING(gdss[i]);
    }
    hdr.nbytes = (uint32_t) (csize - sizeof(hdr));
    memcpy(msg, &hdr, sizeof(hdr));
    sz = csize;
    if (!connect_local(&sd) || (ssize_t) sz != write(sd, msg, sz)) {
        free(msg);
        return PMIX_ERROR;
    }
    free(msg);
    if (!read_u32(sd, &u32)) {
        close(sd);
        return PMIX_ERR_UNREACH;
    }
    if (PMIX_SUCCESS != (pmix_status_t) u32) {
        close(sd);
        return (pmix_status_t) u32;
    }
    if (!read_u32(sd, &u32) || sizeof(body) < u32) {
        close(sd);
        return PMIX_ERR_UNREACH;
    }
    while (got < u32) {
        rd = read(sd, body + got, u32 - got);
        if (0 >= rd) {
            close(sd);
            return PMIX_ERR_UNREACH;
        }
        got += (size_t) rd;
    }
    close(sd);
    /* security\0wire format\0<buffer type>datastore\0 */
    body[sizeof(body) - 1] = '\0';
    csize = choice_name(cpsec, body);
    csize += choice_name(cbf, body + csize);
    *cbt = (uint8_t) body[csize];
    ++csize;
    (void) choice_name(cgds, body + csize);
    return PMIX_SUCCESS;
}

static const char *const ac_psec_native[] = {"native"};
static const char *const ac_bf_v70[] = {AC_BFROPS};
static const char *const ac_gds_hash[] = {AC_GDS};

/* A peer that offers no security method the server uses is refused */
static int case_offer_no_method(void)
{
    static const char *const psecs[] = {"no-such-method"};
    char cpsec[65], cbf[65], cgds[65];
    uint8_t cbt;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    reply = offer_raw(AC_VERSION, psecs, 1, ac_bf_v70, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    return expect_status("an offer with no security method the server uses", reply,
                         PMIX_ERR_NOT_SUPPORTED);
}

/* The server's highest-priority method the peer offers is chosen, in
 * whatever order the peer lists them: munge when the server has it, else
 * native. munge offered alone is chosen when the server has it, and
 * refused otherwise */
static int case_offer_security(void)
{
    static const char *const both[] = {"munge", "native"};
    static const char *const reversed[] = {"native", "munge"};
    static const char *const munge[] = {"munge"};
    char cpsec[65], cbf[65], cgds[65];
    uint8_t cbt;
    pmix_status_t reply;
    pmix_psec_module_t *mod;
    bool have_munge;
    const char *want;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    mod = pmix_psec_base_assign_module("munge");
    have_munge = (NULL != mod && 0 == strcmp(mod->name, "munge"));
    want = have_munge ? "munge" : "native";
    reply = offer_raw(AC_VERSION, both, 2, ac_bf_v70, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (PMIX_SUCCESS != reply || 0 != strcmp(cpsec, want)) {
        fprintf(stdout, "    offering munge and native: %s, chose \"%s\", expected \"%s\"\n",
                PMIx_Error_string(reply), (PMIX_SUCCESS == reply) ? cpsec : "", want);
        return CHILD_FAIL;
    }
    reply = offer_raw(AC_VERSION, reversed, 2, ac_bf_v70, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (PMIX_SUCCESS != reply || 0 != strcmp(cpsec, want)) {
        fprintf(stdout, "    offering native and munge: %s, chose \"%s\", expected \"%s\"\n",
                PMIx_Error_string(reply), (PMIX_SUCCESS == reply) ? cpsec : "", want);
        return CHILD_FAIL;
    }
    reply = offer_raw(AC_VERSION, munge, 1, ac_bf_v70, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (have_munge) {
        if (PMIX_SUCCESS != reply || 0 != strcmp(cpsec, "munge")) {
            fprintf(stdout, "    offering munge alone: %s, chose \"%s\"\n",
                    PMIx_Error_string(reply), (PMIX_SUCCESS == reply) ? cpsec : "");
            return CHILD_FAIL;
        }
        return CHILD_PASS;
    }
    return expect_status("an offer of munge alone to a server without it", reply,
                         PMIX_ERR_NOT_SUPPORTED);
}

/* For a namespace no peer has joined, the wire format and datastore are
 * the first of the peer's the server has, and the buffer type the peer's */
static int case_offer_first_preference(void)
{
    static const char *const bfrops[] = {"v99", AC_BFROPS, "v61"};
    static const char *const gdss[] = {"no-such-gds", AC_GDS};
    char cpsec[65], cbf[65], cgds[65];
    uint8_t cbt = 0;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    reply = offer_raw(AC_VERSION, ac_psec_native, 1, bfrops, 3, PMIX_BFROP_BUFFER_FULLY_DESC,
                      gdss, 2, cpsec, cbf, &cbt, cgds);
    if (PMIX_SUCCESS != reply || 0 != strcmp(cbf, AC_BFROPS) || 0 != strcmp(cgds, AC_GDS) ||
        PMIX_BFROP_BUFFER_FULLY_DESC != cbt) {
        fprintf(stdout, "    %s: chose \"%s\", buffer type %u, \"%s\"\n",
                PMIx_Error_string(reply), cbf, (unsigned) cbt, cgds);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A later peer of a namespace gets the wire format and buffer type its
 * first peer has, or is refused if it does not offer that wire format */
static int case_offer_namespace_wire(void)
{
    static const char *const older[] = {"v61"};
    static const char *const both[] = {"v61", AC_BFROPS};
    char cpsec[65], cbf[65], cgds[65], *msg;
    uint8_t cbt = 0;
    uint32_t index;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || !read_u32(sd, &index)) {
        fprintf(stdout, "    the namespace's first client was refused: %s\n",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    reply = offer_raw(AC_VERSION, ac_psec_native, 1, older, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (PMIX_ERR_NOT_SUPPORTED != reply) {
        fprintf(stdout, "    offering only another wire format: %s, expected %s\n",
                PMIx_Error_string(reply), PMIx_Error_string(PMIX_ERR_NOT_SUPPORTED));
        return CHILD_FAIL;
    }
    reply = offer_raw(AC_VERSION, ac_psec_native, 1, both, 2, PMIX_BFROP_BUFFER_FULLY_DESC,
                      ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (PMIX_SUCCESS != reply || 0 != strcmp(cbf, AC_BFROPS) ||
        PMIX_BFROP_BUFFER_NON_DESC != cbt) {
        fprintf(stdout, "    offering it second: %s, chose \"%s\", buffer type %u\n",
                PMIx_Error_string(reply), cbf, (unsigned) cbt);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A namespace whose first client - rank 0, this process's uid - has
 * connected, and a second namespace, AC_USERNS, whose ranks are
 * registered as another uid and which holds the same wire format, as if
 * a client of its own had connected. Returns the first client's socket,
 * or -1 */
#define AC_OTHER_UID ((uid_t) (getuid() + 4242))
#define AC_USERNS    "accept.user"
static int named_rank_server(void)
{
    pmix_namespace_t *ns, *uns;
    pmix_proc_t proc;
    pmix_nspace_t name;
    char *msg;
    size_t sz;
    int sd = -1;
    uint32_t index;
    pmix_rank_t r;
    pmix_status_t reply;

    ac_nprocs = 2;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return -1;
    }
    PMIX_LOAD_NSPACE(name, AC_USERNS);
    reply = PMIx_server_register_nspace(name, 2, js_info(2), 1, NULL, NULL);
    if (PMIX_SUCCESS != reply && PMIX_OPERATION_SUCCEEDED != reply) {
        return -1;
    }
    for (r = 0; r < 2; r++) {
        PMIX_LOAD_PROCID(&proc, AC_USERNS, r);
        reply = PMIx_server_register_client(&proc, AC_OTHER_UID, getgid(), NULL, NULL, NULL);
        if (PMIX_SUCCESS != reply && PMIX_OPERATION_SUCCEEDED != reply) {
            return -1;
        }
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || !read_u32(sd, &index)) {
        fprintf(stdout, "    the namespace's first client was refused: %s\n",
                PMIx_Error_string(reply));
        return -1;
    }
    settle(100000);
    if (NULL == (ns = find_ns(AC_NSPACE)) || NULL == (uns = find_ns(AC_USERNS)) ||
        NULL == ns->compat.bfrops) {
        fprintf(stdout, "    the namespaces are not both held, with a wire format\n");
        close(sd);
        return -1;
    }
    uns->compat.bfrops = ns->compat.bfrops;
    uns->compat.type = ns->compat.type;
    return sd;
}

/* The same offer naming rank 1 of AC_USERNS, registered as another uid;
 * its rank 7, which is not registered; and a namespace that is not
 * registered: the three answers must be the same */
static int offer_all(const char *what, const char *const bfrops[], int nbf, uint8_t bt)
{
    static const char *const nss[3] = {AC_USERNS, AC_USERNS, AC_OTHERNS};
    static const pmix_rank_t rks[3] = {1, 7, 0};
    char p[3][65], b[3][65], g[3][65];
    uint8_t t[3] = {0, 0, 0};
    pmix_status_t r[3];
    int n;

    for (n = 0; n < 3; n++) {
        offer_nspace = nss[n];
        offer_rank = rks[n];
        r[n] = offer_raw(AC_VERSION, ac_psec_native, 1, bfrops, nbf, bt, ac_gds_hash, 1, p[n],
                         b[n], &t[n], g[n]);
    }
    offer_nspace = AC_NSPACE;
    offer_rank = 0;
    for (n = 1; n < 3; n++) {
        if (r[0] != r[n] ||
            (PMIX_SUCCESS == r[0] && (0 != strcmp(b[0], b[n]) || t[0] != t[n] ||
                                      0 != strcmp(p[0], p[n]) || 0 != strcmp(g[0], g[n])))) {
            fprintf(stdout, "    %s: %s:%u %s \"%s\" %u, %s:%u %s \"%s\" %u\n", what, nss[0],
                    rks[0], PMIx_Error_string(r[0]), (PMIX_SUCCESS == r[0]) ? b[0] : "",
                    (unsigned) t[0], nss[n], rks[n], PMIx_Error_string(r[n]),
                    (PMIX_SUCCESS == r[n]) ? b[n] : "", (unsigned) t[n]);
            return CHILD_FAIL;
        }
    }
    return CHILD_PASS;
}

/* On the local socket, a peer naming a rank of a namespace registered as
 * another uid is answered as one naming a rank, or a namespace, not
 * registered: the
 * server's choice is made from what the peer offered, not from the
 * namespace's wire format - and the client is then refused
 * PMIX_ERR_INVALID_CRED */
static int case_offer_other_rank(void)
{
    static const char *const older[] = {AC_TCP_BFROPS};
    static const char *const both[] = {AC_TCP_BFROPS, AC_BFROPS};
    char *msg;
    size_t sz;
    int sd = -1, fsd;
    pmix_status_t reply;

    ack_local = true;
    if (0 > (fsd = named_rank_server())) {
        return CHILD_SETUP;
    }
    if (CHILD_PASS != offer_all("offering only another wire format", older, 1,
                                PMIX_BFROP_BUFFER_NON_DESC) ||
        CHILD_PASS != offer_all("offering it first, with another buffer type", both, 2,
                                PMIX_BFROP_BUFFER_FULLY_DESC)) {
        return CHILD_FAIL;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_USERNS, 1, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (1 != nclient_connected) {
        fprintf(stdout, "    the host was asked about %d clients\n", nclient_connected);
        return CHILD_FAIL;
    }
    close(fsd);
    return expect_status("a client of another uid on a registered rank", reply,
                         PMIX_ERR_INVALID_CRED);
}

/* Over TCP a connect-ack names a buffer type the server does not use: it
 * is refused with PMIX_ERR_BAD_PARAM before the host is asked, as on the
 * local socket, and does not become the namespace's. A client of the rank
 * naming a buffer type there is, then connects */
static int case_tcp_buffer_type(void)
{
    pmix_status_t reply;
    char *msg;
    size_t sz;
    int sd = -1;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    ack_bftype = 7;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    ack_bftype = PMIX_BFROP_BUFFER_NON_DESC;
    if (0 <= sd) {
        close(sd);
        sd = -1;
    }
    if (PMIX_ERR_BAD_PARAM != reply || 0 != nclient_connected) {
        fprintf(stdout, "    a buffer type of 7: %s, the host asked about %d clients\n",
                PMIx_Error_string(reply), nclient_connected);
        return CHILD_FAIL;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || 1 != nclient_connected) {
        return expect_status("a client naming a buffer type there is", reply, PMIX_SUCCESS);
    }
    return CHILD_PASS;
}

/* Over TCP, a client naming a rank of a namespace registered as another
 * uid is answered as one naming a rank not registered: for a security module the server
 * does not have, PMIX_ERR_NOT_SUPPORTED; for a wire format other than its
 * namespace's, PMIX_ERR_INVALID_CRED - the wire format is compared once
 * the client has been validated. The host is not asked about either */
static int case_tcp_other_rank(void)
{
    static const char *const what[2] = {"an unavailable security module",
                                        "a wire format other than its namespace's"};
    static const pmix_status_t want[2] = {PMIX_ERR_NOT_SUPPORTED, PMIX_ERR_INVALID_CRED};
    pmix_rank_t ranks[2] = {1, 7};
    pmix_status_t reply;
    char *msg;
    size_t sz;
    int sd, fsd, n, r;

    if (0 > (fsd = named_rank_server())) {
        return CHILD_SETUP;
    }
    for (n = 0; n < 2; n++) {
        ack_bfrops = (0 == n) ? AC_BFROPS : "v41";
        for (r = 0; r < 2; r++) {
            sd = -1;
            msg = build_ack(PMIX_SIMPLE_CLIENT, AC_USERNS, ranks[r],
                            (0 == n) ? "nosuchsec" : "native", NULL, false, &sz);
            reply = send_ack(msg, sz, &sd);
            free(msg);
            if (0 <= sd) {
                close(sd);
            }
            if (reply != want[n]) {
                fprintf(stdout, "    rank %u with %s: read %s, expected %s\n", ranks[r],
                        what[n], PMIx_Error_string(reply), PMIx_Error_string(want[n]));
                return CHILD_FAIL;
            }
        }
    }
    ack_bfrops = AC_BFROPS;
    close(fsd);
    if (1 != nclient_connected) {
        fprintf(stdout, "    the host was asked about %d clients\n", nclient_connected);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* Whether this server has gds/shmem3 */
static bool have_shmem3(void)
{
    pmix_info_t ginfo;
    pmix_gds_base_module_t *mod;

    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);
    return NULL != mod && 0 == strcmp(mod->name, "shmem3");
}

/* gds/shmem3 hands its segments over the local socket, so a peer there
 * that offers it is given it - the check on the two cases below */
static int case_local_gets_shmem3(void)
{
    static const char *const gdss[] = {"shmem3", AC_GDS};
    char cpsec[65], cbf[65], cgds[65];
    uint8_t cbt = 0;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (!have_shmem3()) {
        return CHILD_SKIP;
    }
    reply = offer_raw(AC_VERSION, ac_psec_native, 1, ac_bf_v70, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      gdss, 2, cpsec, cbf, &cbt, cgds);
    if (PMIX_SUCCESS != reply || 0 != strcmp(cgds, "shmem3")) {
        fprintf(stdout, "    %s: chose \"%s\"\n", PMIx_Error_string(reply),
                (PMIX_SUCCESS == reply) ? cgds : "");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A client on the local socket that was told shmem3, whose namespace then
 * switches to hash before its credential arrives, is taken all the same:
 * it offered hash too. Its job data, written for hash, then describes no
 * segment, and it reports hash. */
static int case_local_switch_mid_handshake(void)
{
    pmix_namespace_t *ns;
    pmix_info_t ginfo;
    char *msg, choice[512], cpsec[65], cbf[65], cgds[65];
    size_t sz, got = 0;
    ssize_t rd;
    uint32_t u32;
    int sd = -1;

    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (!have_shmem3()) {
        return CHILD_SKIP;
    }
    ack_gds = "shmem3," AC_GDS;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    ack_gds = AC_GDS;
    if (NULL == msg || NULL == local_cred || !connect_local(&sd) ||
        (ssize_t) sz != write(sd, msg, sz) || !read_u32(sd, &u32)) {
        free(msg);
        return CHILD_SETUP;
    }
    free(msg);
    if (PMIX_SUCCESS != (pmix_status_t) u32) {
        return expect_status("the offer", (pmix_status_t) u32, PMIX_SUCCESS);
    }
    if (!read_u32(sd, &u32) || sizeof(choice) < u32) {
        return CHILD_SETUP;
    }
    while (got < u32) {
        rd = read(sd, choice + got, u32 - got);
        if (0 >= rd) {
            return CHILD_SETUP;
        }
        got += (size_t) rd;
    }
    /* security\0wire format\0<buffer type>datastore\0 */
    choice[sizeof(choice) - 1] = '\0';
    got = choice_name(cpsec, choice);
    got += choice_name(cbf, choice + got);
    ++got;
    (void) choice_name(cgds, choice + got);
    if (0 != strcmp(cgds, "shmem3")) {
        fprintf(stdout, "    the client was told %s, not shmem3\n", cgds);
        return CHILD_SETUP;
    }
    /* another client of the namespace could not map shmem3 */
    ns = find_ns(AC_NSPACE);
    if (NULL == ns) {
        return CHILD_SETUP;
    }
    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, AC_GDS, PMIX_STRING);
    ns->compat.gds = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);

    if ((ssize_t) local_cred_sz != write(sd, local_cred, local_cred_sz) ||
        !read_u32(sd, &u32)) {
        free(local_cred);
        local_cred = NULL;
        local_cred_sz = 0;
        fprintf(stdout, "    the client was dropped\n");
        return CHILD_FAIL;
    }
    free(local_cred);
    local_cred = NULL;
    local_cred_sz = 0;
    close(sd);
    if (PMIX_SUCCESS != (pmix_status_t) u32) {
        return expect_status("a client told shmem3 whose namespace switched to hash",
                             (pmix_status_t) u32, PMIX_SUCCESS);
    }
    if (NULL == ns->compat.gds || 0 != strcmp(ns->compat.gds->name, AC_GDS)) {
        fprintf(stdout, "    the namespace is on %s\n",
                (NULL == ns->compat.gds) ? "nothing" : ns->compat.gds->name);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A client over TCP is never given gds/shmem3, which needs the local
 * socket: one naming it, and another, is given the other */
static int case_tcp_not_shmem3(void)
{
    pmix_namespace_t *ns;
    pmix_status_t reply;
    char *msg;
    size_t sz;
    int sd = -1;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (!have_shmem3()) {
        return CHILD_SKIP;
    }
    ack_gds = "shmem3," AC_GDS;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    ack_gds = AC_GDS;
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the client was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    ns = find_ns(AC_NSPACE);
    if (NULL == ns || NULL == ns->compat.gds) {
        return CHILD_SETUP;
    }
    if (0 != strcmp(ns->compat.gds->name, AC_GDS)) {
        fprintf(stdout, "    the namespace was given %s\n", ns->compat.gds->name);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A client over TCP that asks to change its namespace's datastore to
 * gds/shmem3 (PMIX_GDS_FALLBACK_CMD) is refused, as it would be at
 * connect: the namespace stays as it was */
static int case_tcp_fallback_not_shmem3(void)
{
    pmix_bfrops_module_t *mod;
    pmix_namespace_t *ns;
    pmix_buffer_t buf;
    pmix_cmd_t cmd = PMIX_GDS_FALLBACK_CMD;
    pmix_ptl_hdr_t hdr;
    pmix_status_t reply;
    const char *name = "shmem3";
    char *msg;
    size_t sz;
    uint32_t index;
    int sd = -1;
    bool ok;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (!have_shmem3()) {
        return CHILD_SKIP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || !read_u32(sd, &index)) {
        fprintf(stdout, "    the client was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_SETUP;
    }
    settle(200000);
    ns = find_ns(AC_NSPACE);
    if (NULL == ns || NULL == ns->compat.gds || 0 != strcmp(ns->compat.gds->name, AC_GDS)) {
        return CHILD_SETUP;
    }

    mod = pmix_bfrops_base_assign_module(eff_bfrops());
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    ok = NULL != mod && PMIX_SUCCESS == mod->pack(&buf, &cmd, 1, PMIX_COMMAND) &&
         PMIX_SUCCESS == mod->pack(&buf, &name, 1, PMIX_STRING);
    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = htonl(index);
    hdr.tag = htonl(PMIX_PTL_TAG_DYNAMIC + 1);
    hdr.nbytes = htonl((uint32_t) buf.bytes_used);
    ok = ok && (ssize_t) sizeof(hdr) == write(sd, &hdr, sizeof(hdr)) &&
         (ssize_t) buf.bytes_used == write(sd, buf.base_ptr, buf.bytes_used);
    PMIX_DESTRUCT(&buf);
    if (!ok) {
        close(sd);
        return CHILD_SETUP;
    }
    settle(300000);
    close(sd);
    if (NULL == ns->compat.gds || 0 != strcmp(ns->compat.gds->name, AC_GDS)) {
        fprintf(stdout, "    the namespace was switched to %s\n",
                (NULL == ns->compat.gds) ? "nothing" : ns->compat.gds->name);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A client over TCP cannot join a namespace that is on gds/shmem3, which
 * its peers read over the local socket - it is refused, whatever else it
 * names */
static int case_tcp_refused_by_shmem3(void)
{
    pmix_namespace_t *ns;
    pmix_info_t ginfo;
    pmix_status_t reply;
    char *msg;
    size_t sz;
    int sd = -1;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (!have_shmem3()) {
        return CHILD_SKIP;
    }
    ns = find_ns(AC_NSPACE);
    if (NULL == ns) {
        return CHILD_SETUP;
    }
    /* as its first peer, on the local socket, would have left it */
    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    ns->compat.gds = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);

    ack_gds = "shmem3," AC_GDS;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    ack_gds = AC_GDS;
    if (0 <= sd) {
        close(sd);
    }
    return expect_status("a client over TCP of a namespace on shmem3", reply,
                         PMIX_ERR_NOT_SUPPORTED);
}

/* Nor can a tool over TCP: one naming a rank of a namespace on
 * gds/shmem3 would take its datastore, and be sent descriptors its
 * transport cannot carry */
static int case_tcp_tool_refused_by_shmem3(void)
{
    pmix_namespace_t *ns;
    pmix_info_t ginfo;
    pmix_status_t reply;
    char *msg;
    size_t sz;
    int sd = -1;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (!have_shmem3()) {
        return CHILD_SKIP;
    }
    ns = find_ns(AC_NSPACE);
    if (NULL == ns) {
        return CHILD_SETUP;
    }
    PMIX_INFO_LOAD(&ginfo, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    ns->compat.gds = pmix_gds_base_assign_module(&ginfo, 1);
    PMIX_INFO_DESTRUCT(&ginfo);

    ack_gds = "shmem3," AC_GDS;
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    ack_gds = AC_GDS;
    if (0 <= sd) {
        close(sd);
    }
    return expect_status("a tool over TCP naming a rank of a namespace on shmem3", reply,
                         PMIX_ERR_NOT_SUPPORTED);
}

/* A list of more than PMIX_PTL_OFFER_MAX_NAMES names, or a name longer
 * than PMIX_PTL_OFFER_MAX_NAMELEN, is refused */
static int case_offer_oversized(void)
{
    const char *many[PMIX_PTL_OFFER_MAX_NAMES + 1];
    const char *one[1];
    char longname[PMIX_PTL_OFFER_MAX_NAMELEN + 2];
    char cpsec[65], cbf[65], cgds[65];
    uint8_t cbt;
    pmix_status_t reply;
    int i;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    for (i = 0; i <= PMIX_PTL_OFFER_MAX_NAMES; i++) {
        many[i] = "native";
    }
    reply = offer_raw(AC_VERSION, many, PMIX_PTL_OFFER_MAX_NAMES + 1, ac_bf_v70, 1,
                      PMIX_BFROP_BUFFER_NON_DESC, ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (PMIX_ERR_BAD_PARAM != reply) {
        fprintf(stdout, "    %d names: %s, expected %s\n", PMIX_PTL_OFFER_MAX_NAMES + 1,
                PMIx_Error_string(reply), PMIx_Error_string(PMIX_ERR_BAD_PARAM));
        return CHILD_FAIL;
    }
    /* the most it takes is taken */
    reply = offer_raw(AC_VERSION, many, PMIX_PTL_OFFER_MAX_NAMES, ac_bf_v70, 1,
                      PMIX_BFROP_BUFFER_NON_DESC, ac_gds_hash, 1, cpsec, cbf, &cbt, cgds);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    %d names: %s\n", PMIX_PTL_OFFER_MAX_NAMES,
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    memset(longname, 'g', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = '\0';
    one[0] = longname;
    reply = offer_raw(AC_VERSION, ac_psec_native, 1, ac_bf_v70, 1, PMIX_BFROP_BUFFER_NON_DESC,
                      one, 1, cpsec, cbf, &cbt, cgds);
    return expect_status("a name longer than the limit", reply, PMIX_ERR_BAD_PARAM);
}

/* ---- a process's groups on the local transport ---- */

static bool gid_listed(const gid_t *gids, size_t n, gid_t gid)
{
    size_t m;

    for (m = 0; NULL != gids && m < n; m++) {
        if (gids[m] == gid) {
            return true;
        }
    }
    return false;
}

/* this process's groups - getgroups() and the effective gid - into own[],
 * which holds `max`; root, with no group beside its effective one, is
 * given one */
static size_t own_groups(gid_t *own, size_t max)
{
    int n = getgroups((int) max - 1, own);

    if (0 > n) {
        n = 0;
    }
    if (!gid_listed(own, (size_t) n, getegid())) {
        own[n++] = getegid();
    }
    if (0 == geteuid() && 1 == n) {
        own[n++] = (gid_t) 54321;
        if (0 != setgroups(2, own)) {
            n = 1;
        }
    }
    return (size_t) n;
}

/* a gid the process does not hold: one the user database lists for its
 * user, where there is one, else one no group entry names */
static gid_t gid_not_held(const gid_t *own, size_t nown)
{
    struct passwd *pw = (0 == geteuid()) ? NULL : getpwuid(geteuid());
    gid_t gid = (gid_t) 54322;
    int n, ng = 256;
#if defined(__APPLE__)
    int list[256];
#else
    gid_t list[256];
#endif

    if (NULL != pw && 0 <= getgrouplist(pw->pw_name, pw->pw_gid, list, &ng)) {
        for (n = 0; n < ng; n++) {
            if (!gid_listed(own, nown, (gid_t) list[n])) {
                return (gid_t) list[n];
            }
        }
    }
    while (NULL != getgrgid(gid) || gid_listed(own, nown, gid)) {
        gid++;
    }
    return gid;
}

/* the accepted peer of nspace:rank */
static pmix_peer_t *accepted_peer(const char *nspace, pmix_rank_t rank)
{
    pmix_peer_t *pr;
    int n;

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != pr && NULL != pr->info && NULL != pr->info->pname.nspace &&
            0 == strcmp(pr->info->pname.nspace, nspace) && rank == pr->info->pname.rank) {
            return pr;
        }
    }
    return NULL;
}

/* whether the peer records this process's groups, as the kernel reports
 * them - on macOS and FreeBSD, up to 16 */
static bool records_groups(const pmix_peer_t *pr, const gid_t *own, size_t nown)
{
    size_t n;

    if (NULL == pr || !pr->kgroups.read || getegid() != pr->kgroups.gid) {
        fprintf(stdout, "    the peer records no effective gid of ours\n");
        return false;
    }
#if defined(SO_PEERGROUPS) || defined(__APPLE__) || defined(__FreeBSD__)
    if (NULL == pr->kgroups.gids) {
        fprintf(stdout, "    the peer records no groups\n");
        return false;
    }
    for (n = 0; n < pr->kgroups.ngids; n++) {
        if (!gid_listed(own, nown, pr->kgroups.gids[n])) {
            fprintf(stdout, "    the peer records gid %lu, which we do not hold\n",
                    (unsigned long) pr->kgroups.gids[n]);
            return false;
        }
    }
    for (n = 0; n < nown; n++) {
        if (!gid_listed(pr->kgroups.gids, pr->kgroups.ngids, own[n]) &&
            16 != pr->kgroups.ngids) {
            fprintf(stdout, "    the peer does not record our gid %lu\n",
                    (unsigned long) own[n]);
            return false;
        }
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(own, nown, n);
#endif
    return true;
}

/* A process on the local transport has the groups the kernel reports for
 * it recorded on its peer, and acts under the effective gid the kernel
 * reports - the offer carries no gid of its own, so a claim in the
 * credential changes nothing. `how`:
 *   0 - a client, which claims its own gid;
 *   1 - a tool claiming one of its supplementary groups;
 *   2 - a tool claiming a gid it does not hold */
static int case_local_groups(int how)
{
    pmix_byte_object_t blob;
    gid_t own[1024], claim, want;
    size_t nown;
    char *msg;
    size_t sz, n;
    int sd = -1;
    uint32_t index;
    pmix_status_t reply;
    bool tool = (0 != how);

    nown = own_groups(own, sizeof(own) / sizeof(own[0]));
    claim = getegid();
    if (1 == how) {
        for (n = 0; n < nown && own[n] == getegid(); n++) {
        }
        if (n == nown) {
            fprintf(stdout, "    SKIP: this process has no group beside its effective one\n");
            return CHILD_PASS;
        }
        claim = own[n];
    } else if (2 == how) {
        claim = gid_not_held(own, nown);
    }
    want = getegid();
    ack_local = true;
    ack_cred_gid = claim;
    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    if (tool) {
        msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", &blob, false, &sz);
    } else {
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    }
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS == reply) {
        reply = tool ? tool_replies(sd) : (read_u32(sd, &index) ? PMIX_SUCCESS : PMIX_ERR_UNREACH);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the %s was refused: %s\n", tool ? "tool" : "client",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    if ((uint32_t) want != host_gid) {
        fprintf(stdout, "    claimed gid %lu, the host was given gid %u, expected %lu\n",
                (unsigned long) claim, host_gid, (unsigned long) want);
        return CHILD_FAIL;
    }
    if (!records_groups(accepted_peer(tool ? AC_TOOLNS : AC_NSPACE, 0), own, nown)) {
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_local_groups_client(void)
{
    return case_local_groups(0);
}
static int run_local_groups_tool_held(void)
{
    return case_local_groups(1);
}
static int run_local_groups_tool_not_held(void)
{
    return case_local_groups(2);
}

/* A server whose host did not ask for tool support refuses every tool -
 * however it found the server - before the host is asked */
static int case_no_tool_support(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    no_tool_support = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the tool\n");
        return CHILD_FAIL;
    }
    return expect_status("a tool on a server without tool support", reply,
                         PMIX_ERR_NOT_SUPPORTED);
}

/* A scheduler or a system controller is reached only by tools - a
 * runtime asking for an allocation, a tool of the system - so one whose
 * host passes no PMIX_SERVER_TOOL_SUPPORT takes them */
static int case_system_role_takes_tools(const char *role)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    omit_tool_support = true;
    system_role = role;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != (reply = tool_replies(sd))) {
        fprintf(stdout, "    the server refused the tool: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (1 != ntool_connected) {
        fprintf(stdout, "    the host was asked about %d tools, not 1\n", ntool_connected);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_scheduler_takes_tools(void)
{
    return case_system_role_takes_tools(PMIX_SERVER_SCHEDULER);
}
static int run_sysctrlr_takes_tools(void)
{
    return case_system_role_takes_tools(PMIX_SERVER_SYS_CONTROLLER);
}

/* ... and one whose host says PMIX_SERVER_TOOL_SUPPORT false has asked for
 * a server nothing can use: the init fails */
static int case_system_role_no_tools(const char *role)
{
    pmix_status_t rc;

    no_tool_support = true;
    system_role = role;
    rc = start_server(&mymodule, false, getuid());
    fprintf(stdout, "    PMIx_server_init: %s\n", PMIx_Error_string(rc));
    return (PMIX_SUCCESS == rc) ? CHILD_FAIL : CHILD_PASS;
}
static int run_scheduler_no_tools(void)
{
    return case_system_role_no_tools(PMIX_SERVER_SCHEDULER);
}
static int run_sysctrlr_no_tools(void)
{
    return case_system_role_no_tools(PMIX_SERVER_SYS_CONTROLLER);
}

static void dereg_client_rank(void);

/* wait up to `secs` for a lost-connection event - the server raises them
 * a moment after the loss - and return how many came */
static int wait_lost(int secs)
{
    int n;

    for (n = 0; n < secs * 10 && 0 == nlost; n++) {
        usleep(100000);
    }
    return nlost;
}

static void register_lost(void)
{
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION;

    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
}

/* A client accepted over the local socket, and left connected: sd. With
 * `close_it`, the connection is then closed while this process runs on,
 * as an exec closes it */
static bool local_client(int *sd, bool close_it)
{
    char *msg;
    size_t sz;
    uint32_t index;
    pmix_status_t reply;

    ack_local = true;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, sd);
    free(msg);
    if (PMIX_SUCCESS != reply || !read_u32(*sd, &index)) {
        return false;
    }
    settle(100000);
    if (close_it) {
        close(*sd);
        *sd = -1;
        settle(300000);
    }
    return true;
}

/* A live client on the local socket is not taken over by a TCP
 * connection sending its pid - which a server of this release refuses
 * outright, as it does any peer of this release on TCP */
static int case_live_local_tcp_pid(void)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) ||
        !build_blob_pid(&blob, getpid())) {
        return CHILD_SETUP;
    }
    register_lost();
    if (!local_client(&sd1, false)) {
        return CHILD_SETUP;
    }
    /* the live client is of this release, so a connection naming its rank
     * over TCP claims this release too - and is refused before anything
     * of the rank is looked at */
    ack_local = false;
    ack_tcp_current = true;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (PMIX_ERR_LOCAL_URI_REQUIRED != reply) {
        fprintf(stdout, "    a TCP connection sending the live client's pid read %s\n",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(300000);
    if (0 != nlost || 1 != count_live(AC_NSPACE, 0)) {
        fprintf(stdout, "    %d losses; %d live connections for the rank\n", nlost,
                count_live(AC_NSPACE, 0));
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A tool that closes its connection while it runs on - a disconnect - is
 * gone at once */
static int case_tool_lost(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    register_lost();
    ack_local = true;
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sd);
    }
    if (PMIX_SUCCESS != reply) {
        return CHILD_SETUP;
    }
    settle(100000);
    close(sd);
    if (1 != wait_lost(3)) {
        fprintf(stdout, "    %d lost-connection events for the disconnected tool\n", nlost);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A client the server drops - here for a message past the size limit - is
 * lost at once, though its process runs on. The limit is set either way a
 * site can set it: through bfrops_base_max_unpack_size, the one size
 * limit, which bounds a message as well as an unpack, or through the
 * deprecated ptl_base_max_msg_size, which still applies */
static int server_drop_lost(const char *param, const char *value)
{
    pmix_ptl_hdr_t hdr;
    int sd = -1;

    setenv(param, value, 1);
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    register_lost();
    if (!local_client(&sd, false)) {
        return CHILD_SETUP;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.tag = htonl(PMIX_PTL_TAG_DYNAMIC + 1);
    hdr.nbytes = htonl(8u * 1024u * 1024u);
    if (sizeof(hdr) != write(sd, &hdr, sizeof(hdr))) {
        return CHILD_SETUP;
    }
    if (1 != wait_lost(3)) {
        fprintf(stdout, "    %d lost-connection events for the dropped client\n", nlost);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

static int case_server_drop_lost(void)
{
    return server_drop_lost("PMIX_MCA_ptl_base_max_msg_size", "1");
}

static int case_ceiling_drop_lost(void)
{
    return server_drop_lost("PMIX_MCA_bfrops_base_max_unpack_size", "1048576");
}

/* A client whose connection over the local socket closes while its
 * process runs on - this one, as an exec closes it - is lost at once, and
 * its rank may connect again */
static int case_closed_is_lost(void)
{
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    register_lost();
    if (!local_client(&sd1, true)) {
        return CHILD_SETUP;
    }
    if (1 != wait_lost(3)) {
        fprintf(stdout, "    %d lost-connection events for the closed connection\n", nlost);
        return CHILD_FAIL;
    }
    ack_local = true;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    return expect_status("the rank connecting again", reply, PMIX_SUCCESS);
}

/* A tool that brings its own identity must name a process: one sending
 * an empty namespace and no rank is refused before the host is asked */
static int case_tool_names_nobody(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, "", PMIX_RANK_INVALID, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the tool\n");
        return CHILD_FAIL;
    }
    return expect_status("a tool naming nobody", reply, PMIX_ERR_BAD_PARAM);
}

/* A tool-client - a tool its host started - naming a rank the host never
 * registered, in its own user's namespace or another's: it is refused
 * before the host is asked, as a client would be. Nothing is built for
 * it */
static int case_tool_new_rank(bool other)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, other ? getuid() + 4242 : getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 7, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the tool\n");
        return CHILD_FAIL;
    }
    return expect_status(other ? "a tool-client on an unregistered rank of another user's "
                                 "namespace"
                               : "a tool-client on an unregistered rank of its own user's "
                                 "namespace",
                         reply, PMIX_ERR_NOT_FOUND);
}
static int run_new_rank_own(void)
{
    return case_tool_new_rank(false);
}
static int run_new_rank_other(void)
{
    return case_tool_new_rank(true);
}

/* A tool-client named a rank the host had not registered, and was refused.
 * Nothing was left behind for it: the host registering that rank
 * afterwards adds a fresh entry with the identity the host gives - the
 * tool's uid, or, in a namespace of another user, that user's */
static int case_register_held(bool other)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info, *held = NULL;
    pmix_proc_t proc;
    char *msg;
    size_t sz, nentries = 0;
    int sd = -1;
    uid_t want = other ? getuid() + 4242 : getuid();
    pmix_status_t reply, rc;

    if (PMIX_SUCCESS != start_server(&mymodule, true, want)) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 7, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_ERR_NOT_FOUND != reply) {
        return expect_status("a tool-client on an unregistered rank", reply, PMIX_ERR_NOT_FOUND);
    }
    settle(100000);
    PMIX_LOAD_PROCID(&proc, AC_NSPACE, 7);
    rc = PMIx_server_register_client(&proc, want, getgid(), NULL, NULL, NULL);
    if (NULL != (ns = find_ns(AC_NSPACE))) {
        PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
            if (7 == info->pname.rank) {
                held = info;
                ++nentries;
            }
        }
    }
    if (1 != nentries || want != held->uid || !held->host_registered) {
        fprintf(stdout, "    the rank has %lu entries%s uid %lu\n", (unsigned long) nentries,
                (NULL == held) ? "" : ", the last", (NULL == held) ? 0UL : (unsigned long) held->uid);
        return CHILD_FAIL;
    }
    return expect_status("registering the rank", (PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc,
                         PMIX_SUCCESS);
}
static int run_register_held_own(void)
{
    return case_register_held(false);
}
static int run_register_held_other(void)
{
    return case_register_held(true);
}

/* A tool of an earlier release with its server's address but no namespace
 * or rank says it is on a client's rank, and sends no name: the host gives
 * it one, and the tool reads the replies it always did. `how`:
 *   0 - a v5.0 tool;
 *   2 - a v5.0 launcher */
static int case_nameless_tool(int how)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    ack_version = "5.0.11";
    ack_bfrops = "v41";
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack((2 == how) ? PMIX_LAUNCHER_CLIENT : PMIX_TOOL_CLIENT, "",
                    PMIX_RANK_INVALID, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sd);
    }
    if (PMIX_SUCCESS != reply || 1 != ntool_connected || 0 != host_nkeys[NSPACE_AT]) {
        fprintf(stdout, "    the tool read %s; the host was asked %d times, given %d names\n",
                PMIx_Error_string(reply), ntool_connected, host_nkeys[NSPACE_AT]);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_nameless_v50(void)
{
    return case_nameless_tool(0);
}
static int run_nameless_launcher(void)
{
    return case_nameless_tool(2);
}

/* A tool that names a namespace and no valid rank keeps the namespace, and
 * the server gives it the lowest rank there no process has. One of this
 * release reads that rank back after its first status; one of an earlier
 * release reads the replies it always did. A namespace that is the host's
 * is refused, before the host is asked. `how`:
 *   0 - two tools of this release, the second while the first is
 *       connected: ranks 0 and 1, read back and given to the host;
 *   1 - a tool of this release naming the host's job is refused;
 *   2 - a tool of an earlier release is given rank 0, and reads no rank;
 *   3 - a tool-client of an earlier release, its namespace not the
 *       host's, is taken as a tool that named itself, at rank 0;
 *   4 - a tool-client of an earlier release naming the host's job is
 *       refused */
static int case_named_no_rank(int how)
{
    static const pmix_rank_t ranks[2] = {PMIX_RANK_WILDCARD, PMIX_RANK_UNDEF};
    const char *ns = (1 == how || 4 == how) ? AC_NSPACE : AC_TOOLNS;
    uint8_t flag = (3 <= how) ? PMIX_TOOL_CLIENT : PMIX_TOOL_GIVEN_ID;
    pmix_rank_t rank = (3 <= how) ? PMIX_RANK_INVALID : PMIX_RANK_WILDCARD;
    uint32_t given;
    char *msg;
    size_t sz;
    int sd[2] = {-1, -1}, n, ntools = (0 == how) ? 2 : 1;
    pmix_status_t reply;

    ack_local = (2 > how);
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    for (n = 0; n < ntools; n++) {
        if (0 == how) {
            rank = ranks[n];
        }
        msg = build_ack(flag, ns, rank, "native", NULL, false, &sz);
        reply = send_ack(msg, sz, &sd[n]);
        free(msg);
        if (1 == how || 4 == how) {
            if (0 != ntool_connected) {
                fprintf(stdout, "    the host was asked about the tool\n");
                return CHILD_FAIL;
            }
            return expect_status("a tool naming the host's job and no valid rank", reply,
                                 PMIX_ERR_EXISTS);
        }
        if (PMIX_SUCCESS == reply && ack_local) {
            reply = read_u32(sd[n], &given) ? PMIX_SUCCESS : PMIX_ERR_UNREACH;
            if (PMIX_SUCCESS == reply && (uint32_t) n != given) {
                fprintf(stdout, "    tool %d read rank %u\n", n, given);
                return CHILD_FAIL;
            }
        }
        if (PMIX_SUCCESS == reply) {
            reply = tool_replies(sd[n]);
        }
        if (PMIX_SUCCESS != reply || n + 1 != ntool_connected ||
            0 != strcmp(host_nspace, ns) || (pmix_rank_t) n != host_rank) {
            fprintf(stdout, "    tool %d read %s; the host was asked %d times, given %s:%u\n", n,
                    PMIx_Error_string(reply), ntool_connected, host_nspace, host_rank);
            return CHILD_FAIL;
        }
    }
    return CHILD_PASS;
}
static int run_named_no_rank_local(void)
{
    return case_named_no_rank(0);
}
static int run_named_no_rank_host_job(void)
{
    return case_named_no_rank(1);
}
static int run_named_no_rank_earlier(void)
{
    return case_named_no_rank(2);
}
static int run_named_no_rank_tool_client(void)
{
    return case_named_no_rank(3);
}
static int run_named_no_rank_tool_client_job(void)
{
    return case_named_no_rank(4);
}

/* The host is told a tool's role by the server alone, from the tool's
 * connect flag - PMIX_LAUNCHER and PMIX_SERVER_SCHEDULER, once each - and
 * never by any copy the tool put in its own info. `how`:
 *   0 - a scheduler whose info names no role: the host is told it is one;
 *   1 - a plain tool whose info names both roles: the host is told neither;
 *   2 - a launcher whose info names both: the host is told it is a
 *       launcher, and not a scheduler */
static int case_role_keys(int how)
{
    static const uint8_t flags[3] = {PMIX_SCHEDULER_WITH_ID, PMIX_TOOL_GIVEN_ID,
                                     PMIX_LAUNCHER_GIVEN_ID};
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;
    int want_launcher = (2 == how) ? 1 : 0, want_scheduler = (0 == how) ? 1 : 0;
    pmix_status_t reply;

    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) ||
        !build_blob_roles(&blob, 0 != how)) {
        return CHILD_SETUP;
    }
    msg = build_ack(flags[how], AC_TOOLNS, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sd);
    }
    if (PMIX_SUCCESS != reply || 1 != ntool_connected || want_launcher != host_nlauncher ||
        want_scheduler != host_nscheduler) {
        fprintf(stdout, "    the tool read %s; the host was given %d PMIX_LAUNCHER and %d "
                "PMIX_SERVER_SCHEDULER\n",
                PMIx_Error_string(reply), host_nlauncher, host_nscheduler);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_role_scheduler(void)
{
    return case_role_keys(0);
}
static int run_role_tool(void)
{
    return case_role_keys(1);
}
static int run_role_launcher(void)
{
    return case_role_keys(2);
}

/* A rank its host prepared a process for with PMIx_server_setup_fork has
 * a token, which a connection on the local socket naming the rank must
 * present. `how`:
 *   0 - a client presenting it is taken;
 *   1 - a client presenting another is refused, the host not asked;
 *   2 - a client presenting none is refused, the host not asked;
 *   3 - a tool on the client's rank presenting none is refused, the host
 *       not asked;
 *   4 - a tool on the client's rank presenting it is taken, and the host
 *       is not given the token;
 *   5 - a client of this release over TCP presenting none is refused
 *       with PMIX_ERR_LOCAL_URI_REQUIRED: this release uses the local
 *       socket;
 *   6 - ...and one presenting it, the same;
 *   7 - a client of an earlier release over TCP, which has none to
 *       present, is taken with the token in the environment of the
 *       process holding its connection;
 *   8 - a tool of this release on the client's rank over TCP, the same
 *       as 5;
 *   9 - a client naming a rank registered but not yet prepared is
 *       refused, the host not asked;
 *  10 - a client declaring an earlier release on the local socket - which
 *       no earlier release uses - is refused, the host not asked, though
 *       the server takes clients of earlier releases over TCP;
 *  11 - a client of an earlier release over TCP whose process has no
 *       token in its environment is refused, the host not asked;
 *  12 - ...and one whose process has the rank's token there, but under
 *       another server's name, is refused the same way;
 *  13 - ...and one whose process has another token there */
static int case_token(int how)
{
    pmix_byte_object_t blob = {NULL, 0};
    pmix_proc_t proc;
    char **env = NULL, *token, *msg, wrong[2 * PMIX_PTL_TOKEN_LEN + 1];
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    /* the token is checked on whichever socket the connection comes */
    ack_local = (5 > how || 9 == how || 10 == how);
    ack_tcp_current = (5 == how || 6 == how || 8 == how);
    if (7 == how || 10 == how || 11 <= how) {
        ack_version = AC_TCP_VERSION;
        ack_bfrops = AC_TCP_BFROPS;
    }
    ac_unprepared = (9 == how);
    if (14 == how) {
        /* fewer descriptors than this process holds */
        setenv("PMIX_MCA_ptl_base_legacy_search_max_fds", "1", 1);
    }
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    /* the rank prepared again: this case says what is presented */
    free(ac_token);
    ac_token = NULL;
    PMIX_LOAD_PROCID(&proc, AC_NSPACE, 0);
    if (9 != how) {
        if (PMIX_SUCCESS != PMIx_server_setup_fork(&proc, &env) ||
            NULL == (token = pmix_getenv(PMIX_PTL_TOKEN_ENV, env))) {
            return CHILD_SETUP;
        }
        /* the hex, after the server's name */
        token = strrchr(token, ';') + 1;
        snprintf(wrong, sizeof(wrong), "%s", token);
        wrong[0] = ('0' == wrong[0]) ? '1' : '0';
        if ((0 == how || 4 == how || 6 == how) && !build_blob_token(&blob, token)) {
            return CHILD_SETUP;
        }
        if (1 == how && !build_blob_token(&blob, wrong)) {
            return CHILD_SETUP;
        }
        if (7 == how || 14 == how) {
            env_token(pmix_getenv(PMIX_PTL_TOKEN_ENV, env));
        } else if (11 == how) {
            env_token(NULL);
        } else if (12 == how || 13 == how) {
            char *named = NULL;

            if (0 > asprintf(&named, "%s.%u;%s", (12 == how) ? "another.server" :
                             pmix_globals.myid.nspace, (12 == how) ? 0 : pmix_globals.myid.rank,
                             (12 == how) ? token : wrong)) {
                return CHILD_SETUP;
            }
            env_token(named);
            free(named);
        }
        PMIx_Argv_free(env);
    }
    msg = build_ack((3 == how || 4 == how || 8 == how) ? PMIX_TOOL_CLIENT : PMIX_SIMPLE_CLIENT,
                    AC_NSPACE, 0, "native",
                    (NULL == blob.bytes) ? NULL : &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (0 == how || 4 == how || 7 == how) {
        if (4 == how && PMIX_SUCCESS == reply) {
            reply = tool_replies(sd);
        }
        if (4 == how && host_token) {
            fprintf(stdout, "    the host was given the token\n");
            return CHILD_FAIL;
        }
        return expect_status("presenting the rank's token", reply, PMIX_SUCCESS);
    }
    if (0 != nclient_connected || 0 != ntool_connected) {
        fprintf(stdout, "    the host was asked\n");
        return CHILD_FAIL;
    }
    if (10 == how) {
        return expect_status("an earlier release on the local socket", reply,
                             PMIX_ERR_NOT_SUPPORTED);
    }
    if (5 == how || 6 == how || 8 == how) {
        return expect_status("this release over TCP", reply, PMIX_ERR_LOCAL_URI_REQUIRED);
    }
    if (14 == how) {
        return expect_status("its process not found within the descriptor limit", reply,
                             PMIX_ERR_INVALID_CRED);
    }
    return expect_status((1 == how || 13 == how) ? "presenting another token" :
                         (12 == how) ? "another server's token" : "presenting none", reply,
                         PMIX_ERR_INVALID_CRED);
}
static int run_token_right(void)
{
    return case_token(0);
}
static int run_token_wrong(void)
{
    return case_token(1);
}
static int run_token_none(void)
{
    return case_token(2);
}
static int run_token_unprepared(void)
{
    return case_token(9);
}
static int run_token_tool_none(void)
{
    return case_token(3);
}
static int run_token_tool_right(void)
{
    return case_token(4);
}
static int run_token_tcp_none(void)
{
    return case_token(5);
}
static int run_token_tcp_right(void)
{
    return case_token(6);
}
static int run_token_tcp_earlier(void)
{
    return case_token(7);
}
#if PMIX_ENABLE_LEGACY_CLIENTS
static int run_token_tcp_earlier_none(void)
{
    return case_token(11);
}
static int run_token_tcp_earlier_other_server(void)
{
    return case_token(12);
}
static int run_token_tcp_earlier_wrong(void)
{
    return case_token(13);
}
static int run_token_tcp_earlier_limit(void)
{
    return case_token(14);
}
#endif
static int run_token_tcp_tool_none(void)
{
    return case_token(8);
}
static int run_earlier_local(void)
{
    return case_token(10);
}

/* ---- a rank's token is bound to the pid that first connects with it ---- */

/* The connect-ack of a client - or, with `tool`, a tool on the client's
 * rank - naming AC_NSPACE:0 and presenting `token`, on the local socket */
static char *pid_ack(const char *token, bool tool, size_t *sz)
{
    pmix_byte_object_t blob = {NULL, 0};
    char *msg;

    ack_local = true;
    if (!build_blob_token(&blob, token)) {
        return NULL;
    }
    msg = build_ack_as_given(tool ? PMIX_TOOL_CLIENT : PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native",
                             &blob, false, sz);
    free(blob.bytes);
    return msg;
}

/* Connect from this process as AC_NSPACE:0 presenting `token`, and read
 * the first status - and, for a success, the index, left in *index with
 * the socket in *sdp */
static pmix_status_t pid_connect(const char *token, int *sdp, uint32_t *index)
{
    pmix_status_t reply;
    size_t sz;
    char *msg;

    if (NULL == (msg = pid_ack(token, false, &sz))) {
        return PMIX_ERROR;
    }
    reply = send_ack(msg, sz, sdp);
    free(msg);
    if (PMIX_SUCCESS == reply && !read_u32(*sdp, index)) {
        reply = PMIX_ERR_UNREACH;
    }
    return reply;
}

/* Disconnect a connection pid_connect made - finalizing first, with
 * `finalize` - and give the server time to see it close */
static bool pid_disconnect(int sd, uint32_t index, bool finalize)
{
    bool ok = true;

    if (finalize) {
        ok = send_finalize(sd, index);
    }
    close(sd);
    settle(300000);
    return ok;
}

/* Connect as AC_NSPACE:0 presenting `token` from a forked child - another
 * pid, left in *cpid if given - and return the first status it read. The
 * child then exits, which closes its connection; the server is given time
 * to see it */
static pmix_status_t pid_connect_child(const char *token, bool tool, pid_t *cpid)
{
    struct sockaddr_un sa;
    pmix_status_t reply = PMIX_ERROR;
    uint32_t u32;
    size_t sz, got;
    ssize_t rd;
    char *msg, *p;
    int fds[2], sd, status;
    pid_t pid;

    if (NULL == pmix_ptl_base.local_listener.uri ||
        NULL == (p = strstr(pmix_ptl_base.local_listener.uri, "usock://")) ||
        NULL == (msg = pid_ack(token, tool, &sz))) {
        return PMIX_ERROR;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", p + strlen("usock://"));
    if (0 != pipe(fds)) {
        free(msg);
        return PMIX_ERROR;
    }
    fflush(stdout);
    pid = fork();
    if (0 == pid) {
        /* only what is safe in the child of a threaded process */
        close(fds[0]);
        u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
        sd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (0 <= sd && 0 == connect(sd, (struct sockaddr *) &sa, sizeof(sa)) &&
            (ssize_t) sz == write(sd, msg, sz)) {
            for (got = 0; got < sizeof(u32); got += (size_t) rd) {
                rd = read(sd, (char *) &u32 + got, sizeof(u32) - got);
                if (0 >= rd) {
                    u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
                    break;
                }
            }
            /* the server's choice: its length and names, then the
             * credential message, and the status that answers it */
            if (NULL != local_cred && PMIX_SUCCESS == (pmix_status_t) ntohl(u32)) {
                char choice[512];
                uint32_t len = 0;

                u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
                for (got = 0, rd = 1; 0 < rd && got < sizeof(len); got += (size_t) rd) {
                    rd = read(sd, (char *) &len + got, sizeof(len) - got);
                }
                len = ntohl(len);
                for (got = 0, rd = 1; 0 < rd && got < len && len <= sizeof(choice);
                     got += (size_t) rd) {
                    rd = read(sd, choice + got, len - got);
                }
                if (0 < rd && got == len &&
                    (ssize_t) local_cred_sz == write(sd, local_cred, local_cred_sz)) {
                    for (got = 0; got < sizeof(u32); got += (size_t) rd) {
                        rd = read(sd, (char *) &u32 + got, sizeof(u32) - got);
                        if (0 >= rd) {
                            u32 = htonl((uint32_t) PMIX_ERR_UNREACH);
                            break;
                        }
                    }
                    /* a client that is taken is sent its index next. One that
                     * left without it could be gone before the server had
                     * sent it, and then it was not taken after all */
                    if (!tool && PMIX_SUCCESS == (pmix_status_t) ntohl(u32)) {
                        for (got = 0, rd = 1; 0 < rd && got < sizeof(len); got += (size_t) rd) {
                            rd = read(sd, (char *) &len + got, sizeof(len) - got);
                        }
                    }
                }
            }
        }
        (void) !write(fds[1], &u32, sizeof(u32));
        _exit(0);
    }
    free(msg);
    free(local_cred);
    local_cred = NULL;
    local_cred_sz = 0;
    close(fds[1]);
    if (0 < pid && (ssize_t) sizeof(u32) == read(fds[0], &u32, sizeof(u32))) {
        reply = (pmix_status_t) ntohl(u32);
    }
    close(fds[0]);
    if (0 < pid) {
        (void) waitpid(pid, &status, 0);
    }
    if (NULL != cpid) {
        *cpid = pid;
    }
    settle(300000);
    return reply;
}

/* Connect from this process as a tool on AC_NSPACE:0 presenting `token`,
 * and read every reply - the socket left in *sdp */
static pmix_status_t pid_connect_tool(const char *token, int *sdp)
{
    pmix_status_t reply;
    size_t sz;
    char *msg;

    if (NULL == (msg = pid_ack(token, true, &sz))) {
        return PMIX_ERROR;
    }
    reply = send_ack(msg, sz, sdp);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(*sdp);
    }
    return reply;
}

/* the rank's token, as setup_fork hands it out - prepared again */
static char *prepare_again(void)
{
    pmix_proc_t proc;
    char **env = NULL, *token, *hex = NULL;

    PMIX_LOAD_PROCID(&proc, AC_NSPACE, 0);
    if (PMIX_SUCCESS == PMIx_server_setup_fork(&proc, &env) &&
        NULL != (token = pmix_getenv(PMIX_PTL_TOKEN_ENV, env)) &&
        NULL != (token = strrchr(token, ';'))) {
        hex = strdup(token + 1);
    }
    PMIx_Argv_free(env);
    return hex;
}

/* A rank's token is bound to the pid of the first client process that
 * connects with it over the local socket. `how`:
 *   0 - that process connects again after it disconnects;
 *   1 - another process (a forked child) presenting the token after the
 *       first disconnected is refused with PMIX_ERR_INVALID_CRED, the host
 *       not asked, and the first process still connects;
 *   2 - the same after the first process finalized: a disconnect does not
 *       unbind the token;
 *   3 - a tool on the rank from another process, once the rank has no
 *       live connection, is refused with PMIX_ERR_EXISTS, the host not
 *       asked; a tool from the first process is taken; the token stays
 *       bound to the first process, which then connects as a client;
 *   4 - once the host prepares the rank again, another process connects
 *       with the new token; the old token is refused, and the new one is
 *       then bound to the other process;
 *   5 - once the host deregisters the rank, registers and prepares it
 *       again, another process connects with the new token, and the old
 *       one is refused;
 *   6 - once the host registers the rank again, another process connects
 *       with the token the rank kept;
 *   7 - the token of a client of this release is bound to its pid alone:
 *       a process that looks as if it started after the bound one - the
 *       same pid, given again once the first had gone - connects with it,
 *       as a client and as a tool. Only a client of an earlier release,
 *       which keeps the token in its environment, is bound to when its
 *       process started too (ptl_legacy_ack.c) */
static int case_token_pid(int how)
{
    pmix_proc_t proc;
    pmix_status_t reply;
    char *fresh = NULL;
    uint32_t index;
    int sd = -1, asked, rc = CHILD_PASS;

    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    reply = pid_connect(ac_token, &sd, &index);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the first connection read %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    /* the server binds the token once it has sent the index: by the time
     * it has seen the connection close, it has */
    if (!pid_disconnect(sd, index, 2 == how)) {
        return CHILD_SETUP;
    }
    if (getpid() != pmix_ptl_base_token_pid(AC_NSPACE, 0)) {
        fprintf(stdout, "    the token is bound to pid %ld, not this process's %ld\n",
                (long) pmix_ptl_base_token_pid(AC_NSPACE, 0), (long) getpid());
        return CHILD_FAIL;
    }
    asked = nclient_connected + ntool_connected;

    switch (how) {
    case 0:
        reply = pid_connect(ac_token, &sd, &index);
        return expect_status("the first process connecting again", reply, PMIX_SUCCESS);

    case 3:
        reply = pid_connect_child(ac_token, true, NULL);
        rc = expect_status("a tool in another process presenting the rank's token", reply,
                           PMIX_ERR_EXISTS);
        if (CHILD_PASS != rc) {
            return rc;
        }
        if (asked != nclient_connected + ntool_connected) {
            fprintf(stdout, "    the host was asked about the tool in another process\n");
            return CHILD_FAIL;
        }
        reply = pid_connect_tool(ac_token, &sd);
        rc = expect_status("a tool in the first process presenting the rank's token", reply,
                           PMIX_SUCCESS);
        if (CHILD_PASS != rc) {
            return rc;
        }
        if (asked + 1 != nclient_connected + ntool_connected) {
            fprintf(stdout, "    the host was asked %d times about the tool\n",
                    nclient_connected + ntool_connected - asked);
            return CHILD_FAIL;
        }
        close(sd);
        settle(300000);
        if (getpid() != pmix_ptl_base_token_pid(AC_NSPACE, 0)) {
            fprintf(stdout, "    after the tool the token is bound to pid %ld, not %ld\n",
                    (long) pmix_ptl_base_token_pid(AC_NSPACE, 0), (long) getpid());
            return CHILD_FAIL;
        }
        reply = pid_connect(ac_token, &sd, &index);
        return expect_status("the first process connecting again after the tool", reply,
                             PMIX_SUCCESS);

    case 1:
    case 2:
        reply = pid_connect_child(ac_token, false, NULL);
        if (asked != nclient_connected + ntool_connected) {
            fprintf(stdout, "    the host was asked about the other process\n");
            return CHILD_FAIL;
        }
        rc = expect_status("another process presenting the rank's token", reply,
                           PMIX_ERR_INVALID_CRED);
        if (CHILD_PASS != rc) {
            return rc;
        }
        reply = pid_connect(ac_token, &sd, &index);
        return expect_status("the first process connecting again after it", reply,
                             PMIX_SUCCESS);

    case 4:
    case 5:
        PMIX_LOAD_PROCID(&proc, AC_NSPACE, 0);
        if (5 == how) {
            PMIx_server_deregister_client(&proc, NULL, NULL);
            reply = PMIx_server_register_client(&proc, getuid(), getgid(), NULL, NULL, NULL);
            if (PMIX_SUCCESS != reply && PMIX_OPERATION_SUCCEEDED != reply) {
                return CHILD_SETUP;
            }
        }
        if (NULL == (fresh = prepare_again())) {
            return CHILD_SETUP;
        }
        reply = pid_connect(ac_token, &sd, &index);
        rc = expect_status("the old token", reply, PMIX_ERR_INVALID_CRED);
        if (CHILD_PASS == rc) {
            reply = pid_connect_child(fresh, false, NULL);
            rc = expect_status("another process presenting the new token", reply, PMIX_SUCCESS);
        }
        if (CHILD_PASS == rc && 4 == how) {
            reply = pid_connect(fresh, &sd, &index);
            rc = expect_status("the first process presenting the new token", reply,
                               PMIX_ERR_INVALID_CRED);
        }
        free(fresh);
        return rc;

    case 6:
        PMIX_LOAD_PROCID(&proc, AC_NSPACE, 0);
        reply = PMIx_server_register_client(&proc, getuid(), getgid(), NULL, NULL, NULL);
        if (PMIX_SUCCESS != reply && PMIX_OPERATION_SUCCEEDED != reply &&
            PMIX_UPDATED != reply) {
            fprintf(stdout, "    registering the rank again read %s\n", PMIx_Error_string(reply));
            return CHILD_SETUP;
        }
        reply = pid_connect_child(ac_token, false, NULL);
        return expect_status("another process presenting the token the rank kept", reply,
                             PMIX_SUCCESS);

    case 7:
        pmix_util_proc_start_test_shift = 1;
        reply = pid_connect(ac_token, &sd, &index);
        rc = expect_status("a later process of the bound pid, as a client", reply,
                           PMIX_SUCCESS);
        if (CHILD_PASS == rc && !pid_disconnect(sd, index, false)) {
            rc = CHILD_SETUP;
        }
        if (CHILD_PASS == rc) {
            reply = pid_connect_tool(ac_token, &sd);
            rc = expect_status("a later process of the bound pid, as a tool", reply,
                               PMIX_SUCCESS);
        }
        pmix_util_proc_start_test_shift = 0;
        return rc;
    }
    return CHILD_SETUP;
}
static int run_token_pid_same(void)
{
    return case_token_pid(0);
}
static int run_token_pid_other(void)
{
    return case_token_pid(1);
}
static int run_token_pid_finalized(void)
{
    return case_token_pid(2);
}
static int run_token_pid_tool(void)
{
    return case_token_pid(3);
}
static int run_token_pid_prepared(void)
{
    return case_token_pid(4);
}
static int run_token_pid_replaced(void)
{
    return case_token_pid(5);
}
static int run_token_pid_registered(void)
{
    return case_token_pid(6);
}
static int run_token_pid_restarted(void)
{
    return case_token_pid(7);
}

/* A tool presenting a rank's token is checked for the token alone, and
 * its connection binds nothing. `how`:
 *   0 - a tool on the rank while a client of it is live is refused with
 *       PMIX_ERR_EXISTS, from another process and from the client's own,
 *       the host not asked;
 *   1 - a tool connecting first leaves the token bound to no pid: a client
 *       in another process then connects and binds it, and the tool's
 *       process is refused as a client */
static int case_token_tool(int how)
{
    pmix_status_t reply;
    uint32_t index;
    pid_t cpid = 0;
    int sd = -1, sd2 = -1, rc, n;

    ack_local = true;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (0 == how) {
        reply = pid_connect(ac_token, &sd, &index);
        if (PMIX_SUCCESS != reply) {
            fprintf(stdout, "    the client read %s\n", PMIx_Error_string(reply));
            return CHILD_FAIL;
        }
        settle(100000);
        reply = pid_connect_child(ac_token, true, NULL);
        rc = expect_status("a tool in another process on the live rank", reply,
                           PMIX_ERR_EXISTS);
        if (CHILD_PASS == rc) {
            reply = pid_connect_tool(ac_token, &sd2);
            rc = expect_status("a tool in the client's process on the live rank", reply,
                               PMIX_ERR_EXISTS);
        }
        if (CHILD_PASS == rc && 0 != ntool_connected) {
            fprintf(stdout, "    the host was asked about a tool\n");
            rc = CHILD_FAIL;
        }
        return rc;
    }

    reply = pid_connect_tool(ac_token, &sd);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the tool read %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    close(sd);
    settle(300000);
    if (0 != pmix_ptl_base_token_pid(AC_NSPACE, 0)) {
        fprintf(stdout, "    the tool bound the token to pid %ld\n",
                (long) pmix_ptl_base_token_pid(AC_NSPACE, 0));
        return CHILD_FAIL;
    }
    reply = pid_connect_child(ac_token, false, &cpid);
    rc = expect_status("a client in another process after the tool", reply, PMIX_SUCCESS);
    if (CHILD_PASS != rc) {
        return rc;
    }
    /* the server answers the client, and then binds the token */
    for (n = 0; n < 500 && 0 == pmix_ptl_base_token_pid(AC_NSPACE, 0); n++) {
        usleep(10000);
    }
    if (0 >= cpid || cpid != pmix_ptl_base_token_pid(AC_NSPACE, 0)) {
        fprintf(stdout, "    the token is bound to pid %ld, not the client's %ld\n",
                (long) pmix_ptl_base_token_pid(AC_NSPACE, 0), (long) cpid);
        return CHILD_FAIL;
    }
    reply = pid_connect(ac_token, &sd, &index);
    return expect_status("the tool's process connecting as a client", reply,
                         PMIX_ERR_INVALID_CRED);
}
static int run_token_tool_live(void)
{
    return case_token_tool(0);
}
static int run_token_tool_first(void)
{
    return case_token_tool(1);
}

/* A server that takes no legacy clients refuses a client or tool of an
 * earlier release, with PMIX_ERR_NOT_SUPPORTED, and the host is not asked.
 * It has no TCP listener, so the connect-ack comes on the local socket -
 * as no process of an earlier release could send it, but the refusal
 * does not depend on how it came */
static int case_legacy_refused(bool tool)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    setenv("PMIX_MCA_ptl_base_legacy_clients", "0", 1);
    ack_local = true;
    ack_version = "5.0.11";
    ack_bfrops = "v41";
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (0 <= pmix_ptl_base.listener.socket) {
        fprintf(stdout, "    the server has a TCP listener\n");
        return CHILD_FAIL;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    if (PMIX_ERR_NOT_FOUND != pmix_progress_thread_pause(PMIX_PTL_LEGACY_SEARCH_THREAD)) {
        fprintf(stdout, "    the server runs the thread that looks for legacy peers\n");
        return CHILD_FAIL;
    }
#endif
    msg = build_ack(tool ? PMIX_TOOL_GIVEN_ID : PMIX_SIMPLE_CLIENT, tool ? AC_TOOLNS : AC_NSPACE,
                    0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != nclient_connected || 0 != ntool_connected) {
        fprintf(stdout, "    the host was asked\n");
        return CHILD_FAIL;
    }
    return expect_status(tool ? "v5.0 tool" : "v5.0 client", reply, PMIX_ERR_NOT_SUPPORTED);
}
static int run_legacy_refused_client(void)
{
    return case_legacy_refused(false);
}
static int run_legacy_refused_tool(void)
{
    return case_legacy_refused(true);
}

/* A tool that names, in its own info, the identity the server sets - the
 * uid, gid, pid, credential type, namespace, version, rank and timeout,
 * and whether the kernel gave its uid and gid, twice each - has the host given the server's alone, once each. The pid
 * is the one the kernel names - here, this process, found holding the
 * connection - and never one the tool sent */
static int case_tool_dup_keys(void)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1, k;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid()) || !build_blob_dups(&blob)) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sd);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the tool was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    for (k = 0; k < NCOUNTED; k++) {
        /* the host is given a timeout only if one was set for it */
        if (1 != host_nkeys[k] && !(PMIx_Check_key(counted_keys[k], PMIX_TIMEOUT) &&
                                    0 == host_nkeys[k] && 0 > host_timeout)) {
            fprintf(stdout, "    the host was given %d copies of %s\n", host_nkeys[k],
                    counted_keys[k]);
            return CHILD_FAIL;
        }
    }
    if ((uint32_t) getuid() != host_uid || (uint32_t) getgid() != host_gid ||
        getpid() != host_pid || 0 != strcmp(host_credtype, "native") ||
        0 != strcmp(host_nspace, AC_TOOLNS) || 4242 == host_timeout ||
        getpid() != host_reqpid || 0 != host_kernel_id) {
        fprintf(stdout,
                "    the host was given uid %u gid %u pid %ld cred %s nspace %s timeout %d "
                "requester pid %ld from kernel %d\n",
                host_uid, host_gid, (long) host_pid, host_credtype, host_nspace, host_timeout,
                (long) host_reqpid, host_kernel_id);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

#if PMIX_ENABLE_LEGACY_CLIENTS
/* A tool of an earlier release that asks for an identity, and whose
 * process the server may not look for - as for another user's, under a
 * server not run as root - is taken, and the host is given no pid: not
 * the one the tool sent */
static int case_tool_denied_pid(void)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid()) ||
        !build_blob_pid(&blob, AC_PID)) {
        return CHILD_SETUP;
    }
    pmix_util_getpid_test_denied = true;
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the tool was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    /* the status comes once the host has answered */
    if (1 != ntool_connected || 0 != host_pid) {
        fprintf(stdout, "    the host was asked %d times, and given pid %ld\n",
                ntool_connected, (long) host_pid);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

static double seconds_since(const struct timeval *t0)
{
    struct timeval t1;

    gettimeofday(&t1, NULL);
    return (double) (t1.tv_sec - t0->tv_sec) + (double) (t1.tv_usec - t0->tv_usec) / 1e6;
}

/* The process of a peer of an earlier release is looked for on a thread
 * of its own. While a search takes two seconds, a client of this release
 * on the local socket is accepted at once; the tool looked for is accepted
 * once its search is done */
static int case_search_concurrent(void)
{
    pmix_byte_object_t blob;
    struct timeval t0;
    char *msg;
    size_t sz;
    int tsd = -1, csd = -1;
    uint32_t u32;
    double took;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    /* the search answers as soon as it starts, which is two seconds on */
    pmix_util_getpid_test_denied = true;
    pmix_ptl_base_legacy_search_test_delay = 2000000;
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", &blob, false, &sz);
    if (!open_ack(msg, sz, &tsd)) {
        return CHILD_SETUP;
    }
    free(msg);
    WAIT_FOR(1 == pmix_ptl_base_waiting_tools());
    settle(200000);
    /* the tool is being looked for: waiting, and the host not asked */
    if (1 != pmix_ptl_base_waiting_tools() || 0 != ntool_connected) {
        fprintf(stdout, "    the tool's search was not under way\n");
        return CHILD_SETUP;
    }

    ack_local = true;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    free(blob.bytes);
    gettimeofday(&t0, NULL);
    reply = send_ack(msg, sz, &csd);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = read_u32(csd, &u32) ? PMIX_SUCCESS : PMIX_ERR_UNREACH;
    }
    took = seconds_since(&t0);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the client was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (1.0 <= took || 1 != nclient_connected || 0 != ntool_connected) {
        fprintf(stdout, "    the client was accepted after %.1f s; the host was asked about "
                        "%d clients and %d tools\n",
                took, nclient_connected, ntool_connected);
        return CHILD_FAIL;
    }
    if (!read_u32(tsd, &u32) || PMIX_SUCCESS != (pmix_status_t) u32 || 1 != ntool_connected) {
        fprintf(stdout, "    the tool was not accepted once its search was done\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* Who owns a TCP peer's connection is asked on the search thread, before
 * the peer is validated. With each look-up taking a second, one that is
 * refused for its owner - a client of a rank registered for another user -
 * is refused only after its look-up. At a cap of two on the peers waiting
 * for one, a third is refused at once, and one that has closed its
 * connection meanwhile is dropped without being looked up */
static int case_owner_search(void)
{
    struct timeval t0;
    char *msg;
    size_t sz;
    int sd[3] = {-1, -1, -1}, n;
    uint32_t u32;
    double took;

    setenv("PMIX_MCA_ptl_base_max_pending_connections", "2", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid() + 101)) {
        return CHILD_SETUP;
    }
    pmix_ptl_base_owner_search_test_delay = 1000000;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    gettimeofday(&t0, NULL);
    for (n = 0; n < 3; n++) {
        if (!open_ack(msg, sz, &sd[n])) {
            return CHILD_SETUP;
        }
        settle(100000);
    }
    free(msg);
    if (!read_u32(sd[2], &u32)) {
        return CHILD_FAIL;
    }
    if (PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) u32) {
        return expect_status("a third peer to look up", (pmix_status_t) u32,
                             PMIX_ERR_OUT_OF_RESOURCE);
    }
    close(sd[1]);
    if (!read_u32(sd[0], &u32) || PMIX_ERR_INVALID_CRED != (pmix_status_t) u32) {
        return expect_status("a client of another user's rank", (pmix_status_t) u32,
                             PMIX_ERR_INVALID_CRED);
    }
    took = seconds_since(&t0);
    if (0.9 > took) {
        fprintf(stdout, "    the owner was not looked up on the search thread: refused "
                        "after %.1f s\n", took);
        return CHILD_FAIL;
    }
    if (0 != nclient_connected) {
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A tool of an earlier release that is refused once its process has been
 * looked for makes way for a tool of its name that waited behind it. The
 * first is refused because the server may not look for it; the second,
 * looked for after the first is refused, is taken */
static int case_search_makes_way(void)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sda = -1, sdb = -1;
    uint32_t u32;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    pmix_util_getpid_test_denied = true;
    pmix_ptl_base_legacy_search_test_delay = 1000000;
    /* the owners of both are looked up before the first's process is */
    pmix_ptl_base_owner_search_test_delay = 600000;
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", &blob, false, &sz);
    if (!open_ack(msg, sz, &sda)) {
        return CHILD_SETUP;
    }
    settle(50000);
    if (!open_ack(msg, sz, &sdb)) {
        return CHILD_SETUP;
    }
    free(msg);
    free(blob.bytes);
    WAIT_FOR(1 == pmix_list_get_size(&pmix_ptl_base.tool_queue));
    /* the second waits its turn while the first is looked for */
    if (1 != pmix_list_get_size(&pmix_ptl_base.tool_queue)) {
        fprintf(stdout, "    %lu tools wait behind the one looked for\n",
                (unsigned long) pmix_list_get_size(&pmix_ptl_base.tool_queue));
        return CHILD_FAIL;
    }
    if (!read_u32(sda, &u32) || PMIX_ERR_INVALID_CRED != (pmix_status_t) u32) {
        fprintf(stdout, "    the first tool was not refused\n");
        return CHILD_FAIL;
    }
    /* the second is looked for a second from now */
    pmix_util_getpid_test_denied = false;
    reply = read_u32(sdb, &u32) ? (pmix_status_t) u32 : PMIX_ERR_UNREACH;
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sdb);
    }
    if (PMIX_SUCCESS != reply || 1 != ntool_connected) {
        fprintf(stdout, "    the second tool was answered %s, and the host asked %d times\n",
                PMIx_Error_string(reply), ntool_connected);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A server finalized while it looks for the processes of three peers of
 * an earlier release finishes the search under way, looks for neither
 * of the others, tells all three they cannot reach it, never asks the
 * host about them, and stops the search thread */
static int case_search_finalize(void)
{
    pmix_byte_object_t blob;
    struct timeval t0;
    char *msg;
    size_t sz;
    int tsd[3], n;
    uint32_t u32;
    double took;
    pmix_status_t rc;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    pmix_util_getpid_test_denied = true;
    pmix_ptl_base_legacy_search_test_delay = 1000000;
    /* the owners of all three are looked up before the first's process is */
    pmix_ptl_base_owner_search_test_delay = 300000;
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", &blob, false, &sz);
    free(blob.bytes);
    for (n = 0; n < 3; n++) {
        if (!open_ack(msg, sz, &tsd[n])) {
            return CHILD_SETUP;
        }
    }
    free(msg);
    WAIT_FOR(3 == pmix_ptl_base_waiting_tools());
    if (3 != pmix_ptl_base_waiting_tools() || 0 != ntool_connected) {
        fprintf(stdout, "    the tools' searches were not under way\n");
        return CHILD_SETUP;
    }
    gettimeofday(&t0, NULL);
    rc = PMIx_server_finalize();
    took = seconds_since(&t0);
    /* the one under way takes a second; all three would take three */
    if (PMIX_SUCCESS != rc || 2.0 <= took) {
        fprintf(stdout, "    finalize returned %s after %.1f s\n", PMIx_Error_string(rc), took);
        return CHILD_FAIL;
    }
    if (0 != ntool_connected) {
        fprintf(stdout, "    the host was asked about a tool\n");
        return CHILD_FAIL;
    }
    for (n = 0; n < 3; n++) {
        if (!read_u32(tsd[n], &u32) || PMIX_ERR_UNREACH != (pmix_status_t) u32) {
            fprintf(stdout, "    tool %d was not told PMIX_ERR_UNREACH\n", n);
            return CHILD_FAIL;
        }
    }
    if (PMIX_ERR_NOT_FOUND != pmix_progress_thread_pause(PMIX_PTL_LEGACY_SEARCH_THREAD)) {
        fprintf(stdout, "    the search thread outlived finalize\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A tool of an earlier release whose wait for its answer is over by the
 * time its turn to be looked for comes is refused with PMIX_ERR_TIMEOUT,
 * and the host is not asked about it */
static int case_search_timeout(void)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;
    uint32_t u32;

    setenv("PMIX_MCA_ptl_base_handshake_wait_time", "1", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    /* were it looked for, it would be taken */
    pmix_util_getpid_test_denied = true;
    pmix_ptl_base_legacy_search_test_delay = 1500000;
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", &blob, false, &sz);
    free(blob.bytes);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    free(msg);
    if (!read_u32(sd, &u32) || PMIX_ERR_TIMEOUT != (pmix_status_t) u32 || 0 != ntool_connected) {
        fprintf(stdout, "    the tool was not refused PMIX_ERR_TIMEOUT before the host was "
                        "asked\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A tool of an earlier release that closes its connection before its turn
 * to be looked for comes is not looked for, and the host is not asked
 * about it */
static int case_search_gone(void)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    /* were it looked for, it would be taken */
    pmix_util_getpid_test_denied = true;
    pmix_ptl_base_legacy_search_test_delay = 1000000;
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", &blob, false, &sz);
    free(blob.bytes);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    free(msg);
    settle(200000);
    close(sd);
    settle(1300000);
    WAIT_FOR(0 == pmix_ptl_base_waiting_tools());
    if (0 != ntool_connected || 0 != pmix_ptl_base_waiting_tools()) {
        fprintf(stdout, "    the host was asked about %d tools, and %lu wait\n", ntool_connected,
                (unsigned long) pmix_ptl_base_waiting_tools());
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
#endif

/* What the host is given for a client whose info claims another uid and
 * gid, and for a tool */
static int case_host_info(bool tool)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;
    uint32_t index;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    if (tool) {
        msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    } else {
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    }
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the %s was refused: %s\n", tool ? "tool" : "client",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (!tool && !read_u32(sd, &index)) {
        return CHILD_FAIL;
    }
    settle(200000);
    if (0 != strcmp(host_credtype, "native")) {
        fprintf(stdout, "    the host was given credential type \"%s\"\n", host_credtype);
        return CHILD_FAIL;
    }
    if ((uint32_t) getuid() != host_uid || (uint32_t) getgid() != host_gid) {
        fprintf(stdout, "    the host was given uid %u gid %u\n", host_uid, host_gid);
        return CHILD_FAIL;
    }
    /* over TCP the pid is the one the kernel finds holding the connection
     * - this process, which sent the connect-ack - not the one the
     * client's library sent */
    if (!tool && (getpid() != host_pid || getpid() != host_reqpid)) {
        fprintf(stdout, "    the host was given pid %d requester pid %d\n", (int) host_pid,
                (int) host_reqpid);
        return CHILD_FAIL;
    }
    /* and the host is told the connection is not a local socket's */
    if (0 != host_kernel_id) {
        fprintf(stdout, "    the host was told from kernel %d\n", host_kernel_id);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A real uid or gid whose value is not of its key's type is ignored: the
 * host is given neither - and, where one of the right type follows, is
 * given that one */
static int case_real_ids(bool tool, bool good)
{
    pmix_byte_object_t blob;
    char *msg;
    size_t sz;
    int sd = -1;
    uint32_t index;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid()) ||
        !build_blob_types(&blob, good)) {
        return CHILD_SETUP;
    }
    msg = tool ? build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", &blob, false, &sz)
               : build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS == reply && tool) {
        reply = tool_replies(sd);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the %s was refused: %s\n", tool ? "tool" : "client",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (!tool && !read_u32(sd, &index)) {
        return CHILD_FAIL;
    }
    settle(200000);
    if (1 != nclient_connected + ntool_connected) {
        return CHILD_FAIL;
    }
    if (!host_real_typed || (good ? 2 : 0) != host_nreal ||
        (good && (AC_REALUID != host_realuid || AC_REALGID != host_realgid))) {
        fprintf(stdout, "    the host was given %d real ids, uid %u gid %u%s\n", host_nreal,
                host_realuid, host_realgid, host_real_typed ? "" : ", not all numbers");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

static int run_real_ids_client(void)
{
    return case_real_ids(false, false);
}

static int run_real_ids_client_good(void)
{
    return case_real_ids(false, true);
}

static int run_real_ids_tool(void)
{
    return case_real_ids(true, false);
}

static int run_real_ids_tool_good(void)
{
    return case_real_ids(true, true);
}

static void noop_cb(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
}

/* the host deregisters a launched tool's rank during its up-call */
#define AC_TCNS "accept.tc"
static void dereg_tc_rank(void)
{
    pmix_proc_t proc;

    PMIX_LOAD_PROCID(&proc, AC_TCNS, 0);
    PMIx_server_deregister_client(&proc, noop_cb, NULL);
}

static int case_tool_rank_dereg(void)
{
    pmix_byte_object_t blob = {NULL, 0};
    char **env = NULL, *token;
    char *msg;
    size_t sz;
    int sd = -1, rc;
    pmix_status_t reply, code = PMIX_ERR_LOST_CONNECTION;
    pmix_proc_t proc;
    pmix_nspace_t ns;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    PMIX_LOAD_NSPACE(ns, AC_TCNS);
    reply = PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
    PMIX_LOAD_PROCID(&proc, AC_TCNS, 0);
    reply = PMIx_server_register_client(&proc, getuid(), getgid(), NULL, NULL, NULL);
    if (PMIX_SUCCESS != reply && PMIX_OPERATION_SUCCEEDED != reply) {
        return CHILD_SETUP;
    }
    /* launched: prepared, and presenting the token it was handed */
    if (PMIX_SUCCESS != PMIx_server_setup_fork(&proc, &env) ||
        NULL == (token = pmix_getenv(PMIX_PTL_TOKEN_ENV, env)) ||
        NULL == (token = strrchr(token, ';')) || !build_blob_token(&blob, token + 1)) {
        return CHILD_SETUP;
    }
    env_token(pmix_getenv(PMIX_PTL_TOKEN_ENV, env));
    PMIx_Argv_free(env);
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    tool_hook = dereg_tc_rank;
    msg = build_ack(PMIX_TOOL_CLIENT, AC_TCNS, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    free(blob.bytes);
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the tool's first status was %s\n", PMIx_Error_string(reply));
        return CHILD_SETUP;
    }
    rc = expect_status("a rank deregistered during the up-call", tool_replies(sd),
                       PMIX_ERR_NOT_FOUND);
    if (CHILD_PASS != rc) {
        return rc;
    }
    /* the host accepted it, so it is told the tool is not connected */
    WAIT_FOR(0 != nlost);
    settle(300000);
    if (1 != nlost || !PMIx_Check_nspace(lost_source.nspace, AC_TCNS)) {
        fprintf(stdout, "    the host was told of %d lost connections\n", nlost);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

static pmix_status_t tool_outcome(int sd, bool needs_id);

/* the host registers a namespace of another user while it decides on a
 * tool, and gives the tool a rank in it */
static void register_other_users(void)
{
    pmix_proc_t proc;
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, AC_OTHERNS);
    PMIx_server_register_nspace(ns, 1, js_info(1), 1, noop_cb, NULL);
    PMIX_LOAD_PROCID(&proc, AC_OTHERNS, 0);
    PMIx_server_register_client(&proc, getuid() + 1, getgid(), NULL, noop_cb, NULL);
}

/* A tool given a rank in a namespace that appeared while the host decided
 * joins it only if the namespace is its own user's */
static int case_tool_joins_other_user(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    tool_hook = register_other_users;
    PMIX_LOAD_PROCID(&tool_answer, AC_OTHERNS, 1);
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    free(msg);
    reply = tool_outcome(sd, true);
    /* the namespace holds the host's processes: a job of the host's,
     * whose name is taken */
    return expect_status("a tool given a rank in another user's namespace", reply,
                         PMIX_ERR_EXISTS);
}

/* The host registers a job of the name a tool is deciding on, during the
 * up-call: with no ranks yet, or - with reg_other_rank - with rank 0 as
 * another uid, the job's user */
#define AC_JOBNS "accept.job"
static bool reg_other_rank = false;
static void register_job_ns(void)
{
    pmix_proc_t proc;
    pmix_nspace_t ns;

    PMIX_LOAD_NSPACE(ns, AC_JOBNS);
    PMIx_server_register_nspace(ns, 2, js_info(2), 1, noop_cb, NULL);
    if (reg_other_rank) {
        PMIX_LOAD_PROCID(&proc, AC_JOBNS, 0);
        PMIx_server_register_client(&proc, getuid() + 1, getgid(), NULL, noop_cb, NULL);
    }
}

/* A tool that named itself, whose name the host registers as a job of
 * its own while it decides on the tool, is refused with PMIX_ERR_EXISTS -
 * whether the job has no ranks yet or has another user's - and the job
 * is left as the host's: it is not marked as a self-started tool's, and
 * the host then registers the job's processes. `other`: the host
 * registers rank 0 as another uid along with the namespace */
static int case_self_named_host_registers(bool other)
{
    pmix_namespace_t *ns;
    pmix_proc_t proc;
    char *msg;
    size_t sz;
    int sd = -1, rc;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    reg_other_rank = other;
    tool_hook = register_job_ns;
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_JOBNS, 1, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    free(msg);
    reply = tool_outcome(sd, false);
    if (1 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the tool %d times\n", ntool_connected);
        return CHILD_FAIL;
    }
    rc = expect_status(other ? "a self-named tool whose name the host registers with another "
                               "user's rank"
                             : "a self-named tool whose name the host registers with no ranks",
                       reply, PMIX_ERR_EXISTS);
    if (CHILD_PASS != rc) {
        return rc;
    }
    settle(200000);
    ns = find_ns(AC_JOBNS);
    if (NULL == ns || ns->self_started) {
        fprintf(stdout, "    the host's namespace is %s\n",
                (NULL == ns) ? "gone" : "marked as a self-started tool's");
        return CHILD_FAIL;
    }
    /* the host goes on to register the job's processes, as the job's user */
    PMIX_LOAD_PROCID(&proc, AC_JOBNS, 1);
    reply = PMIx_server_register_client(&proc, other ? getuid() + 1 : getuid(), getgid(), NULL,
                                        NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == reply) {
        reply = PMIX_SUCCESS;
    }
    return expect_status("the host registering a process of its job", reply, PMIX_SUCCESS);
}
static int run_self_named_job_noranks(void)
{
    return case_self_named_host_registers(false);
}
static int run_self_named_job_other(void)
{
    return case_self_named_host_registers(true);
}

/* A tool the host names, whose namespace the host registers for it - with
 * no ranks - while it decides, joins that namespace: the name came from
 * the host. One namespace of the name, holding the tool's rank */
static int case_host_named_joins_registered(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd = -1, nns = 0, n0 = 0, nother = 0;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    reg_other_rank = false;
    tool_hook = register_job_ns;
    PMIX_LOAD_PROCID(&tool_answer, AC_JOBNS, 0);
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    free(msg);
    reply = tool_outcome(sd, true);
    if (PMIX_SUCCESS != reply) {
        return expect_status("a host-named tool whose namespace the host registers", reply,
                             PMIX_SUCCESS);
    }
    settle(200000);
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL == ns->nspace || 0 != strcmp(ns->nspace, AC_JOBNS)) {
            continue;
        }
        ++nns;
        PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
            if (0 == info->pname.rank) {
                ++n0;
            } else {
                ++nother;
            }
        }
    }
    if (1 != nns || 1 != n0 || 0 != nother) {
        fprintf(stdout, "    %d namespaces of the name, %d entries for rank 0, %d others\n", nns,
                n0, nother);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A tool that named itself into a namespace the host registered before it
 * connected, on a rank the host did not register: the name is a job of
 * the host's, and is taken. Refused before the host is asked */
static int case_self_named_host_job_rank(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_NSPACE, 7, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (0 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the tool\n");
        return CHILD_FAIL;
    }
    return expect_status("a self-named tool on an unregistered rank of a host's job", reply,
                         PMIX_ERR_EXISTS);
}

static void dereg_client_rank(void)
{
    pmix_proc_t proc;

    PMIX_LOAD_PROCID(&proc, AC_NSPACE, 0);
    PMIx_server_deregister_client(&proc, noop_cb, NULL);
}

/* the host deregisters a client while it accepts it: the client is
 * refused, and the host told it is not connected */
static int case_client_rank_dereg(void)
{
    char *msg;
    size_t sz;
    int sd = -1, rc;
    pmix_status_t reply, code = PMIX_ERR_LOST_CONNECTION;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    client_hook = dereg_client_rank;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    rc = expect_status("a client deregistered during the up-call", reply, PMIX_ERR_NOT_FOUND);
    if (CHILD_PASS != rc) {
        return rc;
    }
    WAIT_FOR(0 != nlost);
    settle(300000);
    if (1 != nlost || !PMIx_Check_nspace(lost_source.nspace, AC_NSPACE)) {
        fprintf(stdout, "    the host was told of %d lost connections\n", nlost);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* two connections for one rank, both reaching the host before it answers */
static int case_both_waiting(void)
{
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, n, asked;
    uint32_t r1 = 0, r2 = 0, i1 = 0, i2 = 0;
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;

    host_mode = HOST_DEFERS;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd1)) {
        return CHILD_SETUP;
    }
    WAIT_FOR(1 == ndeferred);
    if (!open_ack(msg, sz, &sd2)) {
        return CHILD_SETUP;
    }
    free(msg);
    settle(300000);
    asked = nclient_connected;
    for (n = 0; n < ndeferred; n++) {
        deferred_cb[n](PMIX_SUCCESS, deferred_cbdata[n]);
    }
    if (!read_u32(sd1, &r1) || (PMIX_SUCCESS == (pmix_status_t) r1 && !read_u32(sd1, &i1))) {
        return CHILD_FAIL;
    }
    if (!read_u32(sd2, &r2) || (PMIX_SUCCESS == (pmix_status_t) r2 && !read_u32(sd2, &i2))) {
        return CHILD_FAIL;
    }
    settle(200000);
    if (1 != asked) {
        fprintf(stdout, "    the host was asked %d times\n", asked);
        return CHILD_FAIL;
    }
    ns = find_ns(AC_NSPACE);
    info = (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
    if (PMIX_SUCCESS != (pmix_status_t) r1 || (int) i1 != info->peerid) {
        fprintf(stdout, "    the first connection read %s, and the rank points at %d not %u\n",
                PMIx_Error_string((pmix_status_t) r1), info->peerid, i1);
        return CHILD_FAIL;
    }
    return expect_status("the second connection", (pmix_status_t) r2, PMIX_ERR_EXISTS);
}

/* a bad credential with a malformed info blob behind it */
static int case_badcred_bad_blob(void)
{
    pmix_byte_object_t blob;
    char junk[16];
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    /* a count far larger than the bytes behind it */
    memset(junk, 0x7f, sizeof(junk));
    blob.bytes = junk;
    blob.size = sizeof(junk);
    ack_badcred = true;
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("a bad credential before a bad blob", reply, PMIX_ERR_INVALID_CRED);
}

/* a host that accepts a tool needing an identity without giving it one */
static int case_tool_no_identity(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    host_mode = HOST_GIVES_NO_ID;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("accepted with no identity", reply, PMIX_ERR_NOT_SUPPORTED);
}

/* the listener's limits: `which` 0 = oversized, 1 = too slow, 2 = the cap */
static int case_listener_limit(int which)
{
    pmix_ptl_hdr_t hdr;
    char *msg;
    size_t sz;
    int sd = -1, sd2 = -1;
    uint32_t st;

    if (1 == which) {
        setenv("PMIX_MCA_ptl_base_connect_ack_timeout", "1", 1);
    } else if (2 == which) {
        setenv("PMIX_MCA_ptl_base_max_pending_connections", "1", 1);
    }
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.nbytes = (0 == which) ? PMIX_MAX_CRED_SIZE + 1 : 64;
    /* all of an oversized header; half of anything else */
    if (!open_ack((char *) &hdr, (0 == which) ? sizeof(hdr) : sizeof(hdr) / 2, &sd)) {
        return CHILD_SETUP;
    }
    if (2 == which) {
        /* a second unfinished connection pushes out the first */
        settle(200000);
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
        if (!open_ack(msg, sz / 2, &sd2)) {
            free(msg);
            return CHILD_SETUP;
        }
        free(msg);
    }
    if (!read_u32(sd, &st)) {
        fprintf(stdout, "    the connection was closed with no status\n");
        return CHILD_FAIL;
    }
    switch (which) {
    case 0:
        return expect_status("an oversized connect-ack", (pmix_status_t) st, PMIX_ERR_BAD_PARAM);
    case 1:
        return expect_status("a connect-ack too slow", (pmix_status_t) st, PMIX_ERR_TIMEOUT);
    default:
        return expect_status("pushed out at the cap", (pmix_status_t) st,
                             PMIX_ERR_OUT_OF_RESOURCE);
    }
}

/* true if the server closes sd within msec, whatever it sends first */
static bool closes_within(int sd, int msec)
{
    struct pollfd pfd;
    char buf[512];
    ssize_t rd;

    while (1) {
        pfd.fd = sd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (0 >= poll(&pfd, 1, msec)) {
            return false;
        }
        rd = recv(sd, buf, sizeof(buf), 0);
        if (0 >= rd) {
            return true;
        }
    }
}

/* a v2.1 tool: connector flag 1, a credential with no trailer, and the
 * v2.1 wire format. Count what follows its first status */
static int case_legacy_tool(void)
{
    pmix_ptl_hdr_t hdr;
    char credbytes[sizeof(uid_t) + sizeof(gid_t)];
    uid_t euid = geteuid();
    gid_t egid = getegid();
    char *msg, buf[2048];
    size_t csize, payload, sz, total = 0, want;
    uint8_t bftype = PMIX_BFROP_BUFFER_NON_DESC;
    uint8_t flag = PMIX_LEGACY_TOOL;
    const char *vers = "2.1.4", *bfr = "v21", *psec = "native";
    int sd = -1;
    uint32_t st;
    struct pollfd pfd;
    ssize_t rd;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    memcpy(credbytes, &euid, sizeof(uid_t));
    memcpy(credbytes + sizeof(uid_t), &egid, sizeof(gid_t));
    payload = strlen(psec) + 1 + sizeof(uint32_t) + sizeof(credbytes) + 1 + 2 * sizeof(uint32_t)
              + strlen(vers) + 1 + strlen(bfr) + 1 + 1 + strlen(AC_GDS) + 1;
    memset(&hdr, 0, sizeof(hdr));
    hdr.pindex = -1;
    hdr.tag = UINT32_MAX;
    hdr.nbytes = (uint32_t) payload;
    sz = sizeof(hdr) + payload;
    msg = (char *) calloc(1, sz);
    memcpy(msg, &hdr, sizeof(hdr));
    csize = sizeof(hdr);
    PMIX_PTL_PUT_STRING(psec);
    PMIX_PTL_PUT_U32(sizeof(credbytes));
    PMIX_PTL_PUT_BLOB(credbytes, sizeof(credbytes));
    PMIX_PTL_PUT_U8(flag);
    PMIX_PTL_PUT_U32(getuid());
    PMIX_PTL_PUT_U32(getgid());
    PMIX_PTL_PUT_STRING(vers);
    PMIX_PTL_PUT_STRING(bfr);
    PMIX_PTL_PUT_U8(bftype);
    PMIX_PTL_PUT_STRING(AC_GDS);
    if (!open_ack(msg, sz, &sd)) {
        free(msg);
        return CHILD_SETUP;
    }
    free(msg);
    if (!read_u32(sd, &st) || PMIX_SUCCESS != (pmix_status_t) st) {
        fprintf(stdout, "    the legacy tool was refused\n");
        return CHILD_FAIL;
    }
    while (1) {
        pfd.fd = sd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (0 >= poll(&pfd, 1, 1500)) {
            break;
        }
        rd = recv(sd, buf, sizeof(buf), 0);
        if (0 >= rd) {
            break;
        }
        total += (size_t) rd;
    }
    /* its namespace, the server's namespace and rank, the last status */
    want = 2 * (PMIX_MAX_NSLEN + 1) + 2 * sizeof(uint32_t);
    if (want != total) {
        fprintf(stdout, "    the legacy tool was sent %zu bytes after its status, not %zu\n",
                total, want);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* a version string that is not a version */
static int case_bad_version(void)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    ack_version = "banana";
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status("a version that is not one", reply, PMIX_ERR_BAD_PARAM);
}

/* A version with a component past 254 is not a version either - it is not
 * read modulo 256, nor as the wildcard 255 */
static int case_wide_version(const char *version)
{
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    ack_version = version;
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    return expect_status(version, reply, PMIX_ERR_BAD_PARAM);
}
static int run_wide_major(void)
{
    return case_wide_version("263.0.0");
}
static int run_wide_release(void)
{
    return case_wide_version("6.1.256");
}
static int run_wildcard_version(void)
{
    return case_wide_version("255.255.255");
}

/* an accepted tool is a live process on its rank */
static int case_tool_counted(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != (reply = tool_replies(sd))) {
        fprintf(stdout, "    the tool was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    ns = find_ns(AC_TOOLNS);
    if (NULL == ns || pmix_list_is_empty(&ns->ranks)) {
        return CHILD_SETUP;
    }
    info = (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
    if (1 != info->proc_cnt) {
        fprintf(stdout, "    the tool's rank counts %d live processes\n", info->proc_cnt);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* the clients-array entries serving a rank, and the rank's live count */
static int rank_peers(const char *nspace, pmix_rank_t rank, int *proc_cnt)
{
    pmix_namespace_t *ns = find_ns(nspace);
    pmix_rank_info_t *info;
    pmix_peer_t *pr;
    int n, count = 0;

    *proc_cnt = -1;
    if (NULL != ns) {
        PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
            if (info->pname.rank == rank) {
                *proc_cnt = info->proc_cnt;
            }
        }
    }
    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != pr && NULL != pr->info && pr->info->pname.rank == rank &&
            PMIx_Check_nspace(pr->info->pname.nspace, nspace)) {
            ++count;
        }
    }
    return count;
}

/* A tool on a rank the host registered as a client finalizes and closes:
 * its connection is retired, and its rank's next connection takes its
 * place */
static int case_tool_client_retired(void)
{
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, npeers, live;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sd1);
    }
    if (PMIX_SUCCESS != reply || !send_finalize(sd1, 0)) {
        free(msg);
        fprintf(stdout, "    the first tool did not connect and finalize: %s\n",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    close(sd1);
    settle(300000);
    npeers = rank_peers(AC_NSPACE, 0, &live);
    if (0 != live) {
        free(msg);
        fprintf(stdout, "    after the tool finalized and closed, its rank counts %d live "
                        "processes\n", live);
        return CHILD_FAIL;
    }
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = tool_replies(sd2);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the rank's next tool was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    npeers = rank_peers(AC_NSPACE, 0, &live);
    if (1 != npeers || 1 != live) {
        fprintf(stdout, "    the rank has %d peers and counts %d live processes\n", npeers,
                live);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A rank's connection, and a second one from the same pid - as a program
 * the process exec'd would connect from - or from another. Either is
 * refused before the host is asked, and the first is left as it was.
 * `how`: 0, a client from the same pid; 1, a client from another pid; 2, a
 * tool from the same pid */
static int case_same_process(int how)
{
    pmix_byte_object_t blob1, blob2;
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION, reply;
    pmix_namespace_t *ns;
    bool tool = (2 == how);
    uint8_t flag = tool ? PMIX_TOOL_GIVEN_ID : PMIX_SIMPLE_CLIENT;
    const char *nspace = tool ? AC_TOOLNS : AC_NSPACE;
    struct pollfd pfd;
    char *msg;
    size_t sz, nlocal = 0;
    int sd1 = -1, sd2 = -1, npeers, live, asked;
    uint32_t index;

    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid()) || !build_blob(&blob1) ||
        !build_blob_pid(&blob2, (1 == how) ? AC_PID + 1 : AC_PID)) {
        return CHILD_SETUP;
    }
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    msg = build_ack(flag, nspace, 0, "native", &blob1, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    free(msg);
    if (PMIX_SUCCESS == reply) {
        reply = tool ? tool_replies(sd1) : (read_u32(sd1, &index) ? PMIX_SUCCESS
                                                                   : PMIX_ERR_UNREACH);
    }
    if (PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the first connection was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(100000);
    asked = nclient_connected + ntool_connected;
    if (NULL != (ns = find_ns(nspace))) {
        nlocal = ns->nlocalprocs;
    }

    msg = build_ack(flag, nspace, 0, "native", &blob2, false, &sz);
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (PMIX_ERR_EXISTS != reply) {
        fprintf(stdout, "    the second connection read %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    /* past the window a lost-connection event is gathered in */
    settle(1500000);
    if (asked != nclient_connected + ntool_connected) {
        fprintf(stdout, "    the host was asked about the second connection\n");
        return CHILD_FAIL;
    }
    pfd.fd = sd1;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (0 != poll(&pfd, 1, 0)) {
        fprintf(stdout, "    the first connection was closed\n");
        return CHILD_FAIL;
    }
    if (0 != nlost) {
        fprintf(stdout, "    %d lost-connection events were raised\n", nlost);
        return CHILD_FAIL;
    }
    npeers = rank_peers(nspace, 0, &live);
    if (1 != npeers || 1 != live) {
        fprintf(stdout, "    the rank has %d peers and counts %d live processes\n", npeers,
                live);
        return CHILD_FAIL;
    }
    ns = find_ns(nspace);
    if (NULL == ns || nlocal != ns->nlocalprocs || 0 != ns->nfinalized) {
        fprintf(stdout, "    the job counts %zu local processes (was %zu), %zu finalized\n",
                (NULL == ns) ? 0 : ns->nlocalprocs, nlocal,
                (NULL == ns) ? 0 : ns->nfinalized);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_same_pid_client(void)
{
    return case_same_process(0);
}
static int run_other_pid_client(void)
{
    return case_same_process(1);
}
static int run_same_pid_tool(void)
{
    return case_same_process(2);
}

/* A tool from the client's pid, on the client's rank, does not take the
 * client's rank over */
static int case_same_pid_other_kind(void)
{
    pmix_byte_object_t blob1, blob2;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    uint32_t index;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) || !build_blob(&blob1) ||
        !build_blob(&blob2)) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob1, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    free(msg);
    if (PMIX_SUCCESS != reply || !read_u32(sd1, &index)) {
        return CHILD_SETUP;
    }
    settle(100000);
    msg = build_ack(PMIX_TOOL_CLIENT, AC_NSPACE, 0, "native", &blob2, false, &sz);
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (0 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the tool\n");
        return CHILD_FAIL;
    }
    return expect_status("a tool from the client's pid on its rank", reply, PMIX_ERR_EXISTS);
}

/* answer the `n`th tool the host held back: `status`, and `id` if given,
 * else the identity it would have been given */
static void answer_tool(int n, pmix_status_t status, const pmix_proc_t *id)
{
    pmix_proc_t proc = (NULL == id) ? deferred_tool_id[n] : *id;

    deferred_tool_cb[n](status, &proc, deferred_tool_cbdata[n]);
}

/* the first status a tool reads, and if that is success, the rest */
static pmix_status_t tool_outcome(int sd, bool needs_id)
{
    char nspace[PMIX_MAX_NSLEN + 1];
    uint32_t u32;
    size_t got;
    ssize_t rd;

    if (!read_u32(sd, &u32)) {
        return PMIX_ERR_UNREACH;
    }
    if (PMIX_SUCCESS != (pmix_status_t) u32) {
        return (pmix_status_t) u32;
    }
    if (needs_id) {
        /* the identity it was given */
        for (got = 0; got < sizeof(nspace); got += (size_t) rd) {
            rd = read(sd, nspace + got, sizeof(nspace) - got);
            if (0 >= rd) {
                return PMIX_ERR_UNREACH;
            }
        }
        if (!read_u32(sd, &u32)) {
            return PMIX_ERR_UNREACH;
        }
    }
    return tool_replies(sd);
}

/* Tools for the host to decide on, held back until answered. The host
 * decides on one tool of a name at a time; tools of other names, and
 * tools it is to name, it is asked about together. `how`:
 *   0 - two tools of one name: the host is asked once, and the second is
 *       refused once the first is accepted;
 *   1 - the same, launched tools of a namespace the host did not register;
 *   2 - the host refuses the first: the second is then put to it, and
 *       accepted;
 *   3 - two tools of different names: the host is asked about both at
 *       once, and accepts both;
 *   4 - a tool the host is to name, and a tool of the name it then gives
 *       it, asked about together: the one answered second is refused;
 *   5 - a waiting tool that closes its connection is never put to the
 *       host;
 *   6 - a tool of a name, a second of that name waiting behind it, and a
 *       tool the host gives that name: the waiting one is refused at once,
 *       without the host being asked */
static int case_tool_queue(int how)
{
    pmix_proc_t named;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, sd3 = -1;
    pmix_status_t first, second, third;
    uint8_t flag = (1 == how) ? PMIX_TOOL_CLIENT : PMIX_TOOL_GIVEN_ID;
    int nasked = (3 == how || 4 == how) ? 2 : 1;

    /* tools the host launched were registered by it before they started,
     * as clients are - their rank is the registered one */
    const char *tns = (1 == how) ? AC_NSPACE : AC_TOOLNS;

    host_mode = HOST_DEFERS_TOOLS;
    if (PMIX_SUCCESS != start_server(&mymodule, 1 == how, getuid())) {
        return CHILD_SETUP;
    }
    if (4 == how) {
        msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    } else {
        msg = build_ack(flag, tns, 0, "native", NULL, false, &sz);
    }
    if (!open_ack(msg, sz, &sd1)) {
        return CHILD_SETUP;
    }
    free(msg);
    WAIT_FOR(1 == ndeferred_tools);
    settle(200000);
    msg = build_ack(flag, tns, (3 == how) ? 1 : 0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd2)) {
        return CHILD_SETUP;
    }
    free(msg);
    WAIT_FOR(2 == pmix_ptl_base_waiting_tools());
    settle(200000);
    if (6 == how) {
        /* a tool the host is to name, asked about at once */
        msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
        if (!open_ack(msg, sz, &sd3)) {
            return CHILD_SETUP;
        }
        free(msg);
        WAIT_FOR(2 == ndeferred_tools);
        settle(200000);
        nasked = 2;
    }
    if (nasked != ntool_connected || nasked != ndeferred_tools) {
        fprintf(stdout, "    with two tools waiting, the host was asked %d times (want %d)\n",
                ntool_connected, nasked);
        return CHILD_FAIL;
    }
    if (6 == how) {
        /* the host gives the third tool the name the other two have */
        PMIX_LOAD_PROCID(&named, AC_TOOLNS, 0);
        answer_tool(1, PMIX_SUCCESS, &named);
        third = tool_outcome(sd3, true);
        if (PMIX_SUCCESS != third) {
            fprintf(stdout, "    the tool the host named read %s\n", PMIx_Error_string(third));
            return CHILD_FAIL;
        }
        second = tool_outcome(sd2, false);
        if (2 != ntool_connected) {
            fprintf(stdout, "    the host was asked about the waiting tool\n");
            return CHILD_FAIL;
        }
        if (PMIX_ERR_EXISTS != second) {
            return expect_status("the waiting tool of the taken name", second, PMIX_ERR_EXISTS);
        }
        answer_tool(0, PMIX_SUCCESS, NULL);
        first = tool_outcome(sd1, false);
        return expect_status("the first tool of the taken name", first, PMIX_ERR_EXISTS);
    }
    if (4 == how) {
        PMIX_LOAD_PROCID(&named, AC_TOOLNS, 0);
        answer_tool(0, PMIX_SUCCESS, &named);
        first = tool_outcome(sd1, true);
        if (PMIX_SUCCESS != first) {
            fprintf(stdout, "    the tool the host named read %s\n", PMIx_Error_string(first));
            return CHILD_FAIL;
        }
        answer_tool(1, PMIX_SUCCESS, NULL);
        second = tool_outcome(sd2, false);
        return expect_status("the tool of the name given meanwhile", second, PMIX_ERR_EXISTS);
    }
    if (3 == how) {
        answer_tool(1, PMIX_SUCCESS, NULL);
        answer_tool(0, PMIX_SUCCESS, NULL);
        first = tool_outcome(sd1, false);
        second = tool_outcome(sd2, false);
        if (PMIX_SUCCESS != first) {
            return expect_status("the first tool", first, PMIX_SUCCESS);
        }
        return expect_status("the second tool", second, PMIX_SUCCESS);
    }
    if (5 == how) {
        close(sd2);
        settle(200000);
    }
    if (2 == how || 5 == how) {
        answer_tool(0, PMIX_ERR_NO_PERMISSIONS, NULL);
    } else {
        answer_tool(0, PMIX_SUCCESS, NULL);
    }
    first = tool_outcome(sd1, false);
    if (2 == how || 5 == how) {
        if (PMIX_ERR_NO_PERMISSIONS != first) {
            fprintf(stdout, "    the refused tool read %s\n", PMIx_Error_string(first));
            return CHILD_FAIL;
        }
    } else if (PMIX_SUCCESS != first) {
        fprintf(stdout, "    the first tool read %s\n", PMIx_Error_string(first));
        return CHILD_FAIL;
    }
    settle(200000);
    if (5 == how) {
        if (1 != ntool_connected) {
            fprintf(stdout, "    the host was asked about a tool that had gone\n");
            return CHILD_FAIL;
        }
        return CHILD_PASS;
    }
    if (0 == how || 1 == how) {
        second = tool_outcome(sd2, false);
        if (1 != ntool_connected) {
            fprintf(stdout, "    the host was asked about the second tool too\n");
            return CHILD_FAIL;
        }
        return expect_status("the second tool of the name", second, PMIX_ERR_EXISTS);
    }
    /* the second tool is the host's to decide on now */
    if (2 != ntool_connected || 2 != ndeferred_tools) {
        fprintf(stdout, "    after the first answer, the host was asked %d times\n",
                ntool_connected);
        return CHILD_FAIL;
    }
    answer_tool(1, PMIX_SUCCESS, NULL);
    second = tool_outcome(sd2, false);
    return expect_status("the second tool", second, PMIX_SUCCESS);
}
/* Tools waiting on the host hold their connections, and have a cap of
 * their own, the pending-connection cap's size: with two waiting at a cap
 * of two, a third is refused before the host is asked */
static int case_tool_cap(void)
{
    char *msg;
    size_t sz;
    int sd[3] = {-1, -1, -1}, n;
    pmix_status_t third;

    setenv("PMIX_MCA_ptl_base_max_pending_connections", "2", 1);
    host_mode = HOST_DEFERS_TOOLS;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    for (n = 0; n < 2; n++) {
        msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, n, "native", NULL, false, &sz);
        if (!open_ack(msg, sz, &sd[n])) {
            return CHILD_SETUP;
        }
        free(msg);
        WAIT_FOR(n + 1 == ndeferred_tools);
    }
    settle(200000);
    if (2 != ntool_connected) {
        fprintf(stdout, "    the host was asked about %d tools, not 2\n", ntool_connected);
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 2, "native", NULL, false, &sz);
    third = send_ack(msg, sz, &sd[2]);
    free(msg);
    if (2 != ntool_connected) {
        fprintf(stdout, "    the host was asked about the third tool\n");
        return CHILD_FAIL;
    }
    return expect_status("a third tool at the cap", third, PMIX_ERR_OUT_OF_RESOURCE);
}

/* A tool waiting on the host does not count toward the cap the listener
 * keeps on connections still sending their connect-ack: with one tool
 * waiting at a cap of two, two connections that have sent nothing are
 * both held, and only a third pushes out the oldest of them. The tool is
 * never dropped */
static int case_tool_cap_listener(void)
{
    char *msg;
    size_t sz;
    int tsd = -1, a = -1, b = -1, c = -1;

    setenv("PMIX_MCA_ptl_base_max_pending_connections", "2", 1);
    host_mode = HOST_DEFERS_TOOLS;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &tsd)) {
        return CHILD_SETUP;
    }
    free(msg);
    WAIT_FOR(1 == ntool_connected);
    settle(200000);
    if (1 != ntool_connected || !connect_server(&a)) {
        return CHILD_SETUP;
    }
    settle(200000);
    if (!connect_server(&b)) {
        return CHILD_SETUP;
    }
    if (closes_within(a, 1000)) {
        fprintf(stdout, "    the waiting tool counted toward the cap - an unfinished "
                        "connection was dropped below it\n");
        return CHILD_FAIL;
    }
    if (!connect_server(&c)) {
        return CHILD_SETUP;
    }
    if (!closes_within(a, 2000)) {
        fprintf(stdout, "    the oldest unfinished connection was kept at the cap\n");
        return CHILD_FAIL;
    }
    if (closes_within(b, 200)) {
        fprintf(stdout, "    a newer unfinished connection was dropped\n");
        return CHILD_FAIL;
    }
    if (closes_within(tsd, 200)) {
        fprintf(stdout, "    the waiting tool was dropped\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* every user is one whose primary group is this process's: the tools
 * tool_of() opens for other uids claim this process's group, which over
 * TCP must be one their user holds */
static int any_user_pwuid(uid_t uid, struct passwd *pwd, char *buf, size_t len,
                          struct passwd **result)
{
    if (len < sizeof("acuser")) {
        return ERANGE;
    }
    memset(pwd, 0, sizeof(*pwd));
    snprintf(buf, len, "acuser");
    pwd->pw_name = buf;
    pwd->pw_uid = uid;
    pwd->pw_gid = getgid();
    *result = pwd;
    return 0;
}

/* Open a tool connection of `uid` - over TCP, where the server takes the
 * owner the kernel's table names, and the test has it name `uid` - and
 * give the server time to queue it. With `want` other than PMIX_SUCCESS,
 * the reply it is refused with instead */
static bool tool_of(uid_t uid, pmix_rank_t rank, pmix_status_t want, int *sd)
{
    char *msg;
    size_t sz;
    bool ok;
    size_t waiting;

    ack_cred_uid = uid;
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, rank, "native", NULL, false, &sz);
    ack_cred_uid = AC_OWN_UID;
    pmix_util_getid_test_owner = uid;
    if (PMIX_SUCCESS == want) {
        waiting = pmix_ptl_base_waiting_tools();
        ok = open_ack(msg, sz, sd);
        free(msg);
        WAIT_FOR(waiting < pmix_ptl_base_waiting_tools());
        settle(200000);
        ok = ok && !closes_within(*sd, 100);
    } else {
        ok = (want == send_ack(msg, sz, sd));
        free(msg);
    }
    pmix_util_getid_test_owner = (uid_t) -1;
    return ok;
}

/* A uid other than the server's and root's may have at most a quarter of
 * the waiting tools: at a cap of eight, two. A third tool of one such uid
 * is refused with PMIX_ERR_OUT_OF_RESOURCE before the host is asked, while
 * the first of another such uid is put to the host; root, and the server's
 * own uid, are held to the cap alone, and fill it. Once the host answers
 * one of the first uid's tools, that uid may have another waiting, and
 * once it has answered all of them no uid has any */
static int case_tool_uid_share(void)
{
    uid_t me = getuid(), ua = getuid() + 101, ub = getuid() + 102;
    int sd[16], n, nsd = 0;
    pmix_rank_t rank = 0;
    pmix_status_t reply;

    pmix_psec_base_gid_ops.pwuid = any_user_pwuid;
    setenv("PMIX_MCA_ptl_base_max_pending_connections", "8", 1);
    host_mode = HOST_DEFERS_TOOLS;
    max_deferred = NDEFER;
    allow_foreign = true;
    if (0 == me) {
        /* root is the server's own uid: there is no third to try */
        fprintf(stdout, "    (running as root: root's tools are the server's own)\n");
    }
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    if (8 != pmix_ptl_base.pending_cap) {
        return CHILD_SETUP;
    }
    /* two of one uid wait, and a third is refused */
    for (n = 0; n < 2; n++) {
        if (!tool_of(ua, rank++, PMIX_SUCCESS, &sd[nsd++])) {
            fprintf(stdout, "    tool %d of uid %lu was not held for the host\n", n,
                    (unsigned long) ua);
            return CHILD_FAIL;
        }
    }
    if (2 != ntool_connected || 2 != pmix_ptl_base_waiting_tools_of(ua)) {
        fprintf(stdout, "    the host was asked about %d tools, %lu of uid %lu waiting\n",
                ntool_connected, (unsigned long) pmix_ptl_base_waiting_tools_of(ua),
                (unsigned long) ua);
        return CHILD_FAIL;
    }
    if (!tool_of(ua, rank++, PMIX_ERR_OUT_OF_RESOURCE, &sd[nsd++]) || 2 != ntool_connected) {
        fprintf(stdout, "    a third tool of uid %lu was not refused with "
                        "PMIX_ERR_OUT_OF_RESOURCE before the host was asked\n",
                (unsigned long) ua);
        return CHILD_FAIL;
    }
    /* the first of another uid waits */
    if (!tool_of(ub, rank++, PMIX_SUCCESS, &sd[nsd++]) || 3 != ntool_connected ||
        1 != pmix_ptl_base_waiting_tools_of(ub)) {
        fprintf(stdout, "    the first tool of uid %lu was not put to the host\n",
                (unsigned long) ub);
        return CHILD_FAIL;
    }
    /* root's tools wait beyond the share */
    if (0 != me) {
        for (n = 0; n < 3; n++) {
            if (!tool_of(0, rank++, PMIX_SUCCESS, &sd[nsd++])) {
                fprintf(stdout, "    root's tool %d was not held for the host\n", n);
                return CHILD_FAIL;
            }
        }
        if (6 != ntool_connected || 0 != pmix_ptl_base_waiting_tools_of(0)) {
            fprintf(stdout, "    with root's tools, the host was asked about %d tools\n",
                    ntool_connected);
            return CHILD_FAIL;
        }
    }
    /* and the server's own fill the cap */
    while (8 > ntool_connected) {
        if (!tool_of(me, rank++, PMIX_SUCCESS, &sd[nsd++])) {
            fprintf(stdout, "    a tool of the server's uid was not held below the cap\n");
            return CHILD_FAIL;
        }
    }
    if (!tool_of(me, rank++, PMIX_ERR_OUT_OF_RESOURCE, &sd[nsd++]) || 8 != ntool_connected) {
        fprintf(stdout, "    a tool of the server's uid beyond the cap was not refused\n");
        return CHILD_FAIL;
    }
    /* the host answers the first uid's first tool: that uid has room for
     * one more */
    answer_tool(0, PMIX_ERR_NO_PERMISSIONS, NULL);
    reply = tool_outcome(sd[0], false);
    if (PMIX_ERR_NO_PERMISSIONS != reply) {
        return expect_status("the answered tool", reply, PMIX_ERR_NO_PERMISSIONS);
    }
    settle(200000);
    if (1 != pmix_ptl_base_waiting_tools_of(ua)) {
        fprintf(stdout, "    with one of its tools answered, uid %lu has %lu waiting\n",
                (unsigned long) ua, (unsigned long) pmix_ptl_base_waiting_tools_of(ua));
        return CHILD_FAIL;
    }
    if (!tool_of(ua, rank++, PMIX_SUCCESS, &sd[nsd++]) || 9 != ntool_connected) {
        fprintf(stdout, "    uid %lu could not have a tool waiting in the room an answer "
                        "made\n",
                (unsigned long) ua);
        return CHILD_FAIL;
    }
    /* the host answers the rest */
    for (n = 1; n < ndeferred_tools; n++) {
        answer_tool(n, PMIX_ERR_NO_PERMISSIONS, NULL);
    }
    settle(300000);
    if (0 != pmix_ptl_base_waiting_tools() || 0 != pmix_ptl_base_waiting_tools_of(ua) ||
        0 != pmix_ptl_base_waiting_tools_of(ub)) {
        fprintf(stdout, "    with every tool answered, %lu wait, %lu of uid %lu and %lu of "
                        "uid %lu\n",
                (unsigned long) pmix_ptl_base_waiting_tools(),
                (unsigned long) pmix_ptl_base_waiting_tools_of(ua), (unsigned long) ua,
                (unsigned long) pmix_ptl_base_waiting_tools_of(ub), (unsigned long) ub);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* Tools of uids other than the host's side - root, the server's own, the
 * host's PMIX_USERID - may hold no more than three quarters of the
 * waiting-tool cap between them: at a cap of eight, six. Three such uids
 * fill that with two tools each, their quarter share, and a tool of a
 * fourth is then refused with PMIX_ERR_OUT_OF_RESOURCE before the host is
 * asked, though it is under its own share. A tool of the server's uid
 * still gets in, twice, filling the cap. Once the host answers one of the
 * foreign tools, the fourth uid has room; and once it has answered every
 * one, none is counted */
static int case_tool_foreign_reserve(void)
{
    uid_t me = getuid(), u[4];
    int sd[16], n, k, nsd = 0;
    pmix_rank_t rank = 0;
    pmix_status_t reply;

    pmix_psec_base_gid_ops.pwuid = any_user_pwuid;
    setenv("PMIX_MCA_ptl_base_max_pending_connections", "8", 1);
    host_mode = HOST_DEFERS_TOOLS;
    max_deferred = NDEFER;
    allow_foreign = true;
    for (n = 0; n < 4; n++) {
        u[n] = me + 101 + n;
    }
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    if (8 != pmix_ptl_base.pending_cap) {
        return CHILD_SETUP;
    }
    for (n = 0; n < 3; n++) {
        for (k = 0; k < 2; k++) {
            if (!tool_of(u[n], rank++, PMIX_SUCCESS, &sd[nsd++])) {
                fprintf(stdout, "    tool %d of uid %lu was not held for the host\n", k,
                        (unsigned long) u[n]);
                return CHILD_FAIL;
            }
        }
    }
    if (6 != ntool_connected || 6 != pmix_ptl_base.foreign_tools) {
        fprintf(stdout, "    the host was asked about %d tools, %lu counted foreign\n",
                ntool_connected, (unsigned long) pmix_ptl_base.foreign_tools);
        return CHILD_FAIL;
    }
    if (!tool_of(u[3], rank++, PMIX_ERR_OUT_OF_RESOURCE, &sd[nsd++]) || 6 != ntool_connected) {
        fprintf(stdout, "    a foreign tool beyond three quarters of the cap was not refused "
                        "with PMIX_ERR_OUT_OF_RESOURCE before the host was asked\n");
        return CHILD_FAIL;
    }
    /* the quarter kept for the host's side */
    for (n = 0; n < 2; n++) {
        if (!tool_of(me, rank++, PMIX_SUCCESS, &sd[nsd++])) {
            fprintf(stdout, "    tool %d of the server's uid did not get in beside the "
                            "foreign tools\n", n);
            return CHILD_FAIL;
        }
    }
    if (8 != ntool_connected || 6 != pmix_ptl_base.foreign_tools) {
        fprintf(stdout, "    with the server's tools, the host was asked about %d tools, %lu "
                        "counted foreign\n",
                ntool_connected, (unsigned long) pmix_ptl_base.foreign_tools);
        return CHILD_FAIL;
    }
    /* an answer to a foreign tool makes room for the fourth uid */
    answer_tool(0, PMIX_ERR_NO_PERMISSIONS, NULL);
    reply = tool_outcome(sd[0], false);
    if (PMIX_ERR_NO_PERMISSIONS != reply) {
        return expect_status("the answered tool", reply, PMIX_ERR_NO_PERMISSIONS);
    }
    settle(200000);
    if (5 != pmix_ptl_base.foreign_tools) {
        fprintf(stdout, "    with one foreign tool answered, %lu are counted\n",
                (unsigned long) pmix_ptl_base.foreign_tools);
        return CHILD_FAIL;
    }
    if (!tool_of(u[3], rank++, PMIX_SUCCESS, &sd[nsd++]) || 9 != ntool_connected) {
        fprintf(stdout, "    the fourth uid could not have a tool waiting in the room an "
                        "answer made\n");
        return CHILD_FAIL;
    }
    for (n = 1; n < ndeferred_tools; n++) {
        answer_tool(n, PMIX_ERR_NO_PERMISSIONS, NULL);
    }
    settle(300000);
    if (0 != pmix_ptl_base_waiting_tools() || 0 != pmix_ptl_base.foreign_tools) {
        fprintf(stdout, "    with every tool answered, %lu wait and %lu are counted foreign\n",
                (unsigned long) pmix_ptl_base_waiting_tools(),
                (unsigned long) pmix_ptl_base.foreign_tools);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* Without PMIX_SERVER_ALLOW_FOREIGN_TOOLS, a tool of a uid other than the
 * server's is refused with PMIX_ERR_NOT_SUPPORTED before the host is asked
 * - but not one of the uid the host named to PMIx_server_init as
 * PMIX_USERID, nor one of root's. Those are put to the host. Running as
 * root, the server is started naming another uid. A server not running as
 * root can name only its own uid - the local socket is given to that user,
 * and only root can give a file away - so it is started naming its own,
 * which it must record, and the recorded uid is then set to another in its
 * place, as a root server's would be */
static int case_tool_host_user(void)
{
    uid_t me = geteuid(), hu, other;
    int sd[3];

    pmix_psec_base_gid_ops.pwuid = any_user_pwuid;
    host_mode = HOST_DEFERS_TOOLS;
    max_deferred = NDEFER;
    allow_foreign = false;
    if (0 == me) {
        hu = 4242;
        other = 4343;
        host_userid = hu;
    } else {
        hu = me + 101;
        other = me + 102;
        host_userid = me;
    }
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    if (!pmix_ptl_base.host_uid_given || host_userid != pmix_ptl_base.host_uid) {
        fprintf(stdout, "    the server did not record the PMIX_USERID it was given (%lu)\n",
                (unsigned long) host_userid);
        return CHILD_FAIL;
    }
    if (0 != me) {
        fprintf(stdout, "    (not running as root: the server named its own uid, and the "
                        "recorded uid is set to %lu)\n",
                (unsigned long) hu);
        pmix_ptl_base.host_uid = hu;
    }
    if (!tool_of(hu, 0, PMIX_SUCCESS, &sd[0]) || 1 != ntool_connected) {
        fprintf(stdout, "    a tool of the host's PMIX_USERID %lu was not put to the host\n",
                (unsigned long) hu);
        return CHILD_FAIL;
    }
    if (!tool_of(other, 1, PMIX_ERR_NOT_SUPPORTED, &sd[1]) || 1 != ntool_connected) {
        fprintf(stdout, "    a tool of uid %lu was not refused with PMIX_ERR_NOT_SUPPORTED "
                        "before the host was asked\n",
                (unsigned long) other);
        return CHILD_FAIL;
    }
    if (0 != me && (!tool_of(0, 2, PMIX_SUCCESS, &sd[2]) || 2 != ntool_connected)) {
        fprintf(stdout, "    a tool of root's was not put to the host\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

#if PMIX_ENABLE_LEGACY_CLIENTS
static uid_t looked_up = (uid_t) -1;

static int note_user_pwuid(uid_t uid, struct passwd *pwd, char *buf, size_t len,
                           struct passwd **result)
{
    looked_up = uid;
    return any_user_pwuid(uid, pwd, buf, len, result);
}

/* Over TCP a tool of a user whose tools are not taken is refused without
 * its groups being asked of the group database; one of a user whose tools
 * are taken has them asked */
static int case_foreign_no_lookup(void)
{
    uid_t other = geteuid() + 101;
    int sd;

    pmix_psec_base_gid_ops.pwuid = note_user_pwuid;
    allow_foreign = false;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    if (!tool_of(other, 0, PMIX_ERR_NOT_SUPPORTED, &sd) || 0 != ntool_connected) {
        fprintf(stdout, "    a tool of uid %lu was not refused\n", (unsigned long) other);
        return CHILD_FAIL;
    }
    if ((uid_t) -1 != looked_up) {
        fprintf(stdout, "    the groups of uid %lu were looked up for a tool that is refused\n",
                (unsigned long) looked_up);
        return CHILD_FAIL;
    }
    pmix_ptl_base.allow_foreign_tools = true;
    host_mode = HOST_DEFERS_TOOLS;
    if (!tool_of(other, 1, PMIX_SUCCESS, &sd) || other != looked_up) {
        fprintf(stdout, "    the groups of uid %lu were not looked up for a tool that is "
                        "taken\n", (unsigned long) other);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
#endif

/* The uid the host named to PMIx_server_init as PMIX_USERID is held to the
 * waiting-tool cap alone, as root and the server's own uid are: at a cap
 * of eight, three of its tools wait where a uid's share is two, while a
 * third of another uid is still refused. As in case_tool_host_user, a
 * server not running as root names its own uid and the recorded uid is
 * then set to another */
static int case_tool_host_user_share(void)
{
    uid_t me = geteuid(), hu, other;
    int sd[8], n, nsd = 0;
    pmix_rank_t rank = 0;

    pmix_psec_base_gid_ops.pwuid = any_user_pwuid;
    setenv("PMIX_MCA_ptl_base_max_pending_connections", "8", 1);
    host_mode = HOST_DEFERS_TOOLS;
    max_deferred = NDEFER;
    allow_foreign = true;
    if (0 == me) {
        hu = 4242;
        other = 4343;
        host_userid = hu;
    } else {
        hu = me + 101;
        other = me + 102;
        host_userid = me;
    }
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    if (8 != pmix_ptl_base.pending_cap || !pmix_ptl_base.host_uid_given) {
        return CHILD_SETUP;
    }
    pmix_ptl_base.host_uid = hu;
    for (n = 0; n < 3; n++) {
        if (!tool_of(hu, rank++, PMIX_SUCCESS, &sd[nsd++])) {
            fprintf(stdout, "    tool %d of the host's PMIX_USERID %lu was not held for the "
                            "host\n",
                    n, (unsigned long) hu);
            return CHILD_FAIL;
        }
    }
    if (3 != ntool_connected) {
        fprintf(stdout, "    with three tools of uid %lu, the host was asked about %d\n",
                (unsigned long) hu, ntool_connected);
        return CHILD_FAIL;
    }
    for (n = 0; n < 2; n++) {
        if (!tool_of(other, rank++, PMIX_SUCCESS, &sd[nsd++])) {
            fprintf(stdout, "    tool %d of uid %lu was not held for the host\n", n,
                    (unsigned long) other);
            return CHILD_FAIL;
        }
    }
    if (!tool_of(other, rank++, PMIX_ERR_OUT_OF_RESOURCE, &sd[nsd++]) || 5 != ntool_connected) {
        fprintf(stdout, "    a third tool of uid %lu was not refused with "
                        "PMIX_ERR_OUT_OF_RESOURCE\n",
                (unsigned long) other);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* next_tool passes over the queue once each time it runs: with six tools
 * of one name waiting behind a seventh the host is deciding on, a tool of
 * another name that arrives is put to the host after the six are looked at
 * once each, and not looked at again after it is asked about */
static int case_tool_queue_scan(void)
{
    int sd[8], n;
    size_t before, visits;

    setenv("PMIX_MCA_ptl_base_max_pending_connections", "64", 1);
    host_mode = HOST_DEFERS_TOOLS;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    for (n = 0; n < 7; n++) {
        if (!tool_of(AC_OWN_UID, 0, PMIX_SUCCESS, &sd[n])) {
            return CHILD_SETUP;
        }
    }
    if (1 != ntool_connected || 7 != pmix_ptl_base_waiting_tools()) {
        fprintf(stdout, "    with seven tools of one name, the host was asked %d times and "
                        "%lu wait\n",
                ntool_connected, (unsigned long) pmix_ptl_base_waiting_tools());
        return CHILD_SETUP;
    }
    before = pmix_ptl_base.tool_queue_visits;
    if (!tool_of(AC_OWN_UID, 1, PMIX_SUCCESS, &sd[7]) || 2 != ntool_connected) {
        fprintf(stdout, "    the tool of another name was not put to the host\n");
        return CHILD_FAIL;
    }
    visits = pmix_ptl_base.tool_queue_visits - before;
    if (7 != visits) {
        fprintf(stdout, "    asking about one tool behind six waiting looked at %lu queue "
                        "entries, not 7\n",
                (unsigned long) visits);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* The payload of a connect-ack is allocated as it arrives, and the bytes
 * allocated for all connections still sending theirs are bounded by
 * ptl_base_max_pending_bytes - 32 KiB here. When a step does not fit, the
 * oldest connections holding payload are dropped until it does, as at the
 * pending-connection cap, so that whoever fills the limit cannot keep
 * everyone out. Twelve connections each name a payload of
 * PMIX_MAX_CRED_SIZE and send ten bytes of it: each is given 4 KiB, eight
 * fill the limit, and each of the last four drops one of the first four
 * with PMIX_ERR_OUT_OF_RESOURCE. The newest, sending enough to need more
 * room, drops the oldest left. A client still connects, dropping the next
 * oldest, and gives its room back. Once the others close nothing is held,
 * and a connection whose payload outgrows the whole limit is dropped
 * itself */
static int case_pending_bytes(void)
{
    pmix_ptl_hdr_t hdr;
    char bytes[40000];
    char *msg;
    size_t sz;
    int sd[12], csd = -1, big = -1, n;
    uint32_t st;
    pmix_status_t reply;

    setenv("PMIX_MCA_ptl_base_max_pending_bytes", "32768", 1);
    setenv("PMIX_MCA_ptl_base_max_pending_connections", "64", 1);
    setenv("PMIX_MCA_ptl_base_connect_ack_timeout", "0", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    if (32768 != pmix_ptl_base.max_pending_bytes) {
        fprintf(stdout, "    ptl_base_max_pending_bytes is %lu\n",
                (unsigned long) pmix_ptl_base.max_pending_bytes);
        return CHILD_FAIL;
    }
    memset(&hdr, 0, sizeof(hdr));
    hdr.nbytes = PMIX_MAX_CRED_SIZE;
    memset(bytes, 'x', sizeof(bytes));
    for (n = 0; n < 12; n++) {
        if (!connect_server(&sd[n]) ||
            (ssize_t) sizeof(hdr) != write(sd[n], &hdr, sizeof(hdr)) ||
            10 != write(sd[n], bytes, 10)) {
            return CHILD_SETUP;
        }
        settle(20000);
    }
    settle(200000);
    if (8 * 4096 != pmix_ptl_base.pending_bytes) {
        fprintf(stdout, "    twelve connections hold %lu bytes, not %d within the limit\n",
                (unsigned long) pmix_ptl_base.pending_bytes, 8 * 4096);
        return CHILD_FAIL;
    }
    for (n = 0; n < 12; n++) {
        if (4 <= n && closes_within(sd[n], 50)) {
            fprintf(stdout, "    connection %d, one of the newest eight, was dropped\n", n);
            return CHILD_FAIL;
        }
        if (4 > n) {
            if (!read_u32(sd[n], &st)) {
                fprintf(stdout, "    connection %d, one of the oldest four, was not dropped\n",
                        n);
                return CHILD_FAIL;
            }
            if (PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) st) {
                return expect_status("one of the oldest connections", (pmix_status_t) st,
                                     PMIX_ERR_OUT_OF_RESOURCE);
            }
        }
    }
    /* the newest needs more room: the oldest left goes */
    if (5000 != write(sd[11], bytes, 5000)) {
        return CHILD_SETUP;
    }
    if (!read_u32(sd[4], &st) || PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) st) {
        fprintf(stdout, "    the oldest connection was not dropped to let the newest grow\n");
        return CHILD_FAIL;
    }
    if (closes_within(sd[11], 50)) {
        fprintf(stdout, "    the connection that grew was dropped\n");
        return CHILD_FAIL;
    }
    settle(100000);
    if (8 * 4096 != pmix_ptl_base.pending_bytes) {
        fprintf(stdout, "    after the newest grew, %lu bytes are held, not %d\n",
                (unsigned long) pmix_ptl_base.pending_bytes, 8 * 4096);
        return CHILD_FAIL;
    }
    /* an ordinary client still connects, dropping the next oldest, and
     * gives its room back */
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &csd);
    free(msg);
    if (PMIX_SUCCESS != reply || 1 != nclient_connected) {
        return expect_status("a client beside the held connections", reply, PMIX_SUCCESS);
    }
    if (!read_u32(sd[5], &st) || PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) st) {
        fprintf(stdout, "    the oldest connection was not dropped to let a client in\n");
        return CHILD_FAIL;
    }
    settle(100000);
    if (7 * 4096 != pmix_ptl_base.pending_bytes) {
        fprintf(stdout, "    after the client connected, %lu bytes are held, not %d\n",
                (unsigned long) pmix_ptl_base.pending_bytes, 7 * 4096);
        return CHILD_FAIL;
    }
    for (n = 0; n < 12; n++) {
        close(sd[n]);
    }
    settle(300000);
    if (0 != pmix_ptl_base.pending_bytes) {
        fprintf(stdout, "    with every connection closed, %lu bytes are held\n",
                (unsigned long) pmix_ptl_base.pending_bytes);
        return CHILD_FAIL;
    }
    /* one whose payload would need more than the whole limit */
    if (!connect_server(&big) || (ssize_t) sizeof(hdr) != write(big, &hdr, sizeof(hdr)) ||
        (ssize_t) sizeof(bytes) != write(big, bytes, sizeof(bytes))) {
        return CHILD_SETUP;
    }
    if (!read_u32(big, &st) || PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) st) {
        fprintf(stdout, "    a connection outgrowing the whole limit was not dropped\n");
        return CHILD_FAIL;
    }
    close(big);
    settle(100000);
    if (0 != pmix_ptl_base.pending_bytes) {
        fprintf(stdout, "    after the large connection, %lu bytes are held\n",
                (unsigned long) pmix_ptl_base.pending_bytes);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* Stand in for the local listener's transport, so that the kernel gives
 * the uid the test names for each connection accepted: `local_uid` when
 * the server accepts it */
static uid_t local_uid = (uid_t) -1;
static pmix_ptl_module_t uid_transport;

static pmix_status_t test_identity(int sd, uid_t *uid, gid_t *gid, pid_t *pid)
{
    PMIX_HIDE_UNUSED_PARAMS(sd);
    *uid = local_uid;
    *gid = getgid();
    *pid = 0;
    return PMIX_SUCCESS;
}

/* A connection on the local socket whose user is `uid`, and which then
 * sends nothing - or the header of a large payload, and ten bytes of it */
static bool silent_of(uid_t uid, bool payload, int *sd)
{
    pmix_ptl_hdr_t hdr;

    local_uid = uid;
    if (!connect_local(sd)) {
        return false;
    }
    if (payload) {
        memset(&hdr, 0, sizeof(hdr));
        hdr.nbytes = PMIX_MAX_CRED_SIZE;
        if ((ssize_t) sizeof(hdr) != write(*sd, &hdr, sizeof(hdr)) ||
            10 != write(*sd, "0123456789", 10)) {
            return false;
        }
    }
    settle(50000);
    return true;
}

/* On the local socket a tool of a user whose tools are not taken is refused
 * before its credential is read: one with a credential native cannot read is refused for its user,
 * where a tool of the server's own user is refused for the credential */
static int case_foreign_cred_unread(void)
{
    uid_t users[2] = {geteuid(), geteuid() + 101};
    pmix_status_t want[2] = {PMIX_ERR_INVALID_CRED, PMIX_ERR_NOT_SUPPORTED}, reply;
    char *msg;
    size_t sz;
    int sd = -1, n;

    ack_local = true;
    allow_foreign = false;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    uid_transport = *pmix_ptl_base.local_listener.transport;
    uid_transport.peer_identity = test_identity;
    pmix_ptl_base.local_listener.transport = &uid_transport;
    ack_badcred = true;
    for (n = 0; n < 2; n++) {
        local_uid = users[n];
        msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
        reply = send_ack(msg, sz, &sd);
        free(msg);
        close(sd);
        if (want[n] != reply || 0 != ntool_connected) {
            return expect_status((0 == n) ? "a tool of our own user" : "a tool of another user",
                                 reply, want[n]);
        }
    }
    return CHILD_PASS;
}

/* Room for a new connection, at ptl_base_max_pending_connections, is made
 * by the user that has the most waiting: at a cap of four, one connection
 * of a user, though the oldest, outlasts six of another's, which drop
 * their own oldest. A user with none then gets in, at the cost of the one
 * with the most. Connections over TCP, whose users are not known yet,
 * count as one user's: six of those do not drop the first either */
static int case_pending_by_user(void)
{
    uid_t ua = getuid() + 101, ub = getuid() + 102, uc = getuid() + 103;
    int first = -1, other = -1, sd[6], n;

    setenv("PMIX_MCA_ptl_base_max_pending_connections", "4", 1);
    setenv("PMIX_MCA_ptl_base_connect_ack_timeout", "0", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    uid_transport = *pmix_ptl_base.local_listener.transport;
    uid_transport.peer_identity = test_identity;
    pmix_ptl_base.local_listener.transport = &uid_transport;

    if (!silent_of(ua, false, &first)) {
        return CHILD_SETUP;
    }
    for (n = 0; n < 6; n++) {
        if (!silent_of(ub, false, &sd[n])) {
            return CHILD_SETUP;
        }
    }
    if (closes_within(first, 100)) {
        fprintf(stdout, "    six connections of one user dropped the only one of another\n");
        return CHILD_FAIL;
    }
    for (n = 0; n < 6; n++) {
        if ((3 > n) != closes_within(sd[n], 100)) {
            fprintf(stdout, "    of six connections of one user, number %d was %s\n", n,
                    (3 > n) ? "kept" : "dropped");
            return CHILD_FAIL;
        }
    }
    if (!silent_of(uc, false, &other) || closes_within(other, 100) ||
        closes_within(first, 100) || !closes_within(sd[3], 1000)) {
        fprintf(stdout, "    a third user did not get in at the cost of the one with the "
                        "most\n");
        return CHILD_FAIL;
    }
#if PMIX_ENABLE_LEGACY_CLIENTS
    for (n = 0; n < 6; n++) {
        close(sd[n]);
    }
    settle(100000);
    for (n = 0; n < 6; n++) {
        if (!connect_server(&sd[n])) {
            return CHILD_SETUP;
        }
        settle(50000);
    }
    if (closes_within(first, 100) || closes_within(other, 100)) {
        fprintf(stdout, "    connections over TCP dropped one on the local socket\n");
        return CHILD_FAIL;
    }
    if (!closes_within(sd[0], 1000) || closes_within(sd[5], 100)) {
        fprintf(stdout, "    connections over TCP did not drop their own oldest\n");
        return CHILD_FAIL;
    }
#endif
    return CHILD_PASS;
}

/* So is room for payload, at ptl_base_max_pending_bytes: 16 KiB here, so
 * four connections of 4 KiB. One user's only connection outlasts six of
 * another's */
static int case_pending_bytes_by_user(void)
{
    uid_t ua = getuid() + 101, ub = getuid() + 102;
    int first = -1, sd[6], n;

    setenv("PMIX_MCA_ptl_base_max_pending_bytes", "16384", 1);
    setenv("PMIX_MCA_ptl_base_max_pending_connections", "64", 1);
    setenv("PMIX_MCA_ptl_base_connect_ack_timeout", "0", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    uid_transport = *pmix_ptl_base.local_listener.transport;
    uid_transport.peer_identity = test_identity;
    pmix_ptl_base.local_listener.transport = &uid_transport;

    if (!silent_of(ua, true, &first)) {
        return CHILD_SETUP;
    }
    for (n = 0; n < 6; n++) {
        if (!silent_of(ub, true, &sd[n])) {
            return CHILD_SETUP;
        }
    }
    if (4 * 4096 != pmix_ptl_base.pending_bytes) {
        fprintf(stdout, "    %lu bytes are held, not %d\n",
                (unsigned long) pmix_ptl_base.pending_bytes, 4 * 4096);
        return CHILD_FAIL;
    }
    if (closes_within(first, 100)) {
        fprintf(stdout, "    six connections of one user dropped the only one of another\n");
        return CHILD_FAIL;
    }
    for (n = 0; n < 6; n++) {
        if ((3 > n) != closes_within(sd[n], 100)) {
            fprintf(stdout, "    of six connections of one user, number %d was %s\n", n,
                    (3 > n) ? "kept" : "dropped");
            return CHILD_FAIL;
        }
    }
    close(first);
    for (n = 0; n < 6; n++) {
        close(sd[n]);
    }
    settle(200000);
    if (0 != pmix_ptl_base.pending_bytes || !pmix_list_is_empty(&pmix_ptl_base.pending_owners)) {
        fprintf(stdout, "    with every connection closed, %lu bytes and %lu users are "
                        "counted\n",
                (unsigned long) pmix_ptl_base.pending_bytes,
                (unsigned long) pmix_list_get_size(&pmix_ptl_base.pending_owners));
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* At ptl_base_max_pending_connections - two here - the oldest connection
 * still sending its connect-ack is dropped. On the local socket a client
 * that has had its offer answered is still on that list while it builds
 * its credential, so it counts as arriving when the server answers it:
 * A connects first and B after it, A's offer is answered, and C arriving
 * at the cap drops B, not A. A then finishes connecting */
static int case_offer_not_oldest(void)
{
    pmix_ptl_hdr_t hdr;
    char *msg, choice[512];
    size_t sz, got = 0;
    ssize_t rd;
    int sda = -1, sdb = -1, sdc = -1;
    uint32_t u32;

    ack_local = true;
    setenv("PMIX_MCA_ptl_base_max_pending_connections", "2", 1);
    setenv("PMIX_MCA_ptl_base_connect_ack_timeout", "0", 1);
    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    if (NULL == msg || NULL == local_cred || !connect_local(&sda)) {
        free(msg);
        return CHILD_SETUP;
    }
    settle(100000);
    /* B: half a header */
    memset(&hdr, 0, sizeof(hdr));
    hdr.nbytes = 64;
    if (!connect_local(&sdb) ||
        (ssize_t) (sizeof(hdr) / 2) != write(sdb, &hdr, sizeof(hdr) / 2)) {
        free(msg);
        return CHILD_SETUP;
    }
    settle(100000);
    /* A's offer, and the server's choice */
    if ((ssize_t) sz != write(sda, msg, sz) || !read_u32(sda, &u32)) {
        free(msg);
        return CHILD_SETUP;
    }
    free(msg);
    if (PMIX_SUCCESS != (pmix_status_t) u32) {
        return expect_status("the offer", (pmix_status_t) u32, PMIX_SUCCESS);
    }
    if (!read_u32(sda, &u32) || sizeof(choice) < u32) {
        return CHILD_SETUP;
    }
    while (got < u32) {
        rd = read(sda, choice + got, u32 - got);
        if (0 >= rd) {
            return CHILD_SETUP;
        }
        got += (size_t) rd;
    }
    settle(100000);
    /* C, at the cap */
    if (!connect_local(&sdc)) {
        return CHILD_SETUP;
    }
    if (!read_u32(sdb, &u32) || PMIX_ERR_OUT_OF_RESOURCE != (pmix_status_t) u32) {
        fprintf(stdout, "    the connection that had sent half a header was not dropped\n");
        return CHILD_FAIL;
    }
    /* A finishes */
    if ((ssize_t) local_cred_sz != write(sda, local_cred, local_cred_sz) ||
        !read_u32(sda, &u32)) {
        fprintf(stdout, "    the client whose offer was answered was dropped\n");
        return CHILD_FAIL;
    }
    free(local_cred);
    local_cred = NULL;
    local_cred_sz = 0;
    if (PMIX_SUCCESS != (pmix_status_t) u32 || 1 != nclient_connected) {
        return expect_status("the client whose offer was answered", (pmix_status_t) u32,
                             PMIX_SUCCESS);
    }
    close(sdc);
    return CHILD_PASS;
}

static int run_queue_same_name(void)
{
    return case_tool_queue(0);
}
static int run_queue_same_launched(void)
{
    return case_tool_queue(1);
}
static int run_queue_after_refusal(void)
{
    return case_tool_queue(2);
}
static int run_queue_other_names(void)
{
    return case_tool_queue(3);
}
static int run_queue_assigned_name(void)
{
    return case_tool_queue(4);
}
static int run_queue_gone(void)
{
    return case_tool_queue(5);
}
static int run_queue_conflict_at_once(void)
{
    return case_tool_queue(6);
}

/* A tool waits for the host's answer for ptl_base_handshake_wait_time -
 * two seconds here - from when it sent its request, and time it spent
 * waiting behind a tool of its name counts. `how`:
 *   0 - the tool ahead is refused after a second: the host is given what
 *       is left, one second;
 *   1 - the tool ahead is refused after the whole wait: the waiting tool
 *       is refused with PMIX_ERR_TIMEOUT, and the host is not asked */
static int case_wait_counts(int how)
{
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    pmix_status_t reply;

    setenv("PMIX_MCA_ptl_base_handshake_wait_time", "2", 1);
    host_mode = HOST_DEFERS_TOOLS;
    max_deferred = 1;
    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd1) || !open_ack(msg, sz, &sd2)) {
        return CHILD_SETUP;
    }
    free(msg);
    settle((0 == how) ? 1200000 : 2300000);
    WAIT_FOR(1 == ntool_connected);
    if (1 != ntool_connected) {
        fprintf(stdout, "    the host was asked about %d tools of one name\n", ntool_connected);
        return CHILD_FAIL;
    }
    answer_tool(0, PMIX_ERR_NO_PERMISSIONS, NULL);
    reply = tool_outcome(sd2, false);
    if (1 == how) {
        if (1 != ntool_connected) {
            fprintf(stdout, "    the host was asked about a tool whose wait was over\n");
            return CHILD_FAIL;
        }
        return expect_status("the tool whose wait was over", reply, PMIX_ERR_TIMEOUT);
    }
    if (2 != ntool_connected || 1 != host_timeout) {
        fprintf(stdout, "    the host was asked %d times, the last to answer in %d seconds\n",
                ntool_connected, host_timeout);
        return CHILD_FAIL;
    }
    return expect_status("the waiting tool", reply, PMIX_SUCCESS);
}
static int run_wait_left(void)
{
    return case_wait_counts(0);
}
static int run_wait_over(void)
{
    return case_wait_counts(1);
}

/* A host that is slow, or a process that goes, while the host decides.
 * The server asks the host to answer within ptl_base_handshake_wait_time
 * - one second here - and waits two more. `how`:
 *   0 - a client the host answers late: it reads PMIX_ERR_TIMEOUT, its rank
 *       is held until the answer, and the late yes is followed by telling
 *       the host the client is not connected;
 *   1 - the same for a tool, and a second tool of its name is not put to
 *       the host until the late answer is in;
 *   2 - a client the host answers no to late: nothing more is said;
 *   3 - a client that goes while the host decides, and the host says yes:
 *       the host is told it is not connected;
 *   4 - the same for a tool */
static int case_host_late(int how)
{
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION, reply;
    bool tool = (1 == how || 4 == how);
    const char *nspace = tool ? AC_TOOLNS : AC_NSPACE;
    char *msg;
    size_t sz;
    int sd = -1, sd2 = -1;
    uint32_t index;

    setenv("PMIX_MCA_ptl_base_handshake_wait_time", "1", 1);
    host_mode = tool ? HOST_DEFERS_TOOLS : HOST_DEFERS;
    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid())) {
        return CHILD_SETUP;
    }
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    msg = build_ack(tool ? PMIX_TOOL_GIVEN_ID : PMIX_SIMPLE_CLIENT, nspace, 0, "native", NULL,
                    false, &sz);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    WAIT_FOR(1 == ndeferred + ndeferred_tools);
    if (1 != ndeferred + ndeferred_tools) {
        return CHILD_SETUP;
    }
    if (1 != host_timeout) {
        fprintf(stdout, "    the host was asked to answer in %d seconds\n", host_timeout);
        return CHILD_FAIL;
    }
    if (3 == how || 4 == how) {
        /* the process goes; the host then says yes */
        close(sd);
        settle(200000);
        if (tool) {
            answer_tool(0, PMIX_SUCCESS, NULL);
        } else {
            deferred_cb[0](PMIX_SUCCESS, deferred_cbdata[0]);
        }
    } else {
        reply = tool ? tool_outcome(sd, false)
                     : (read_u32(sd, &index) ? (pmix_status_t) index : PMIX_ERR_UNREACH);
        if (PMIX_ERR_TIMEOUT != reply) {
            fprintf(stdout, "    the process waiting on a slow host read %s\n",
                    PMIx_Error_string(reply));
            return CHILD_FAIL;
        }
        /* another connection of the name, while the answer is awaited */
        if (!open_ack(msg, sz, &sd2)) {
            return CHILD_SETUP;
        }
        settle(300000);
        if (tool) {
            if (1 != ntool_connected) {
                fprintf(stdout, "    a second tool of the name was put to the host\n");
                return CHILD_FAIL;
            }
        } else if (!read_u32(sd2, &index) || PMIX_ERR_EXISTS != (pmix_status_t) index) {
            fprintf(stdout, "    a second client of the rank was not refused\n");
            return CHILD_FAIL;
        }
        if (tool) {
            answer_tool(0, PMIX_SUCCESS, NULL);
        } else {
            deferred_cb[0]((2 == how) ? PMIX_ERR_NO_PERMISSIONS : PMIX_SUCCESS,
                           deferred_cbdata[0]);
        }
    }
    free(msg);
    /* past the window a lost-connection event is gathered in: a process
     * that went may only be found gone once it was accepted */
    settle(1500000);
    if (2 == how) {
        if (0 != nlost) {
            fprintf(stdout, "    the host was told of a client it refused\n");
            return CHILD_FAIL;
        }
        return CHILD_PASS;
    }
    WAIT_FOR(0 != nlost);
    if (1 != nlost || !PMIx_Check_nspace(lost_source.nspace, nspace) || 0 != lost_source.rank) {
        fprintf(stdout, "    the host was told of %d lost connections (last %s:%u)\n", nlost,
                lost_source.nspace, lost_source.rank);
        return CHILD_FAIL;
    }
    if (1 == how && 2 != ntool_connected) {
        fprintf(stdout, "    after the late answer, the waiting tool was not put to the host\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_late_client(void)
{
    return case_host_late(0);
}
static int run_late_tool(void)
{
    return case_host_late(1);
}
static int run_late_no(void)
{
    return case_host_late(2);
}
static int run_gone_client(void)
{
    return case_host_late(3);
}
static int run_gone_tool(void)
{
    return case_host_late(4);
}

/* a host that breaks the one-answer contract */
static int case_contract(int mode)
{
    char *msg;
    size_t sz;
    int sd = -1;
    uint32_t index;
    pmix_status_t reply;

    host_mode = mode;
    if (PMIX_SUCCESS != start_server(&mymodule, HOST_SUCCEEDS_NO_ID != mode, getuid())) {
        return CHILD_SETUP;
    }
    if (HOST_SUCCEEDS_NO_ID == mode) {
        msg = build_ack(PMIX_TOOL_NEEDS_ID, "", 0, "native", NULL, false, &sz);
    } else {
        msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    }
    reply = send_ack(msg, sz, &sd);
    free(msg);
    /* give anything the host's extra answer left queued time to run */
    settle(300000);
    switch (mode) {
    case HOST_CALLS_BACK_THEN_ERRS:
        return expect_status("callback, then an error", reply, PMIX_ERR_NO_PERMISSIONS);
    case HOST_CALLS_BACK_TWICE:
        if (PMIX_SUCCESS != reply || !read_u32(sd, &index)) {
            fprintf(stdout, "    a client answered twice was refused: %s\n",
                    PMIx_Error_string(reply));
            return CHILD_FAIL;
        }
        return CHILD_PASS;
    default:
        return expect_status("success with no identity", reply, PMIX_ERR_NOT_SUPPORTED);
    }
}

/* Stop the server's reads of the namespace's connections, on the progress
 * thread where they run, so a close on one is not seen by them */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *nspace;
} hold_t;

static void hold_fn(int sd, short args, void *cbdata)
{
    hold_t *h = (hold_t *) cbdata;
    pmix_peer_t *pr;
    int n;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != pr && NULL != pr->info && pr->recv_ev_active &&
            PMIx_Check_nspace(pr->info->pname.nspace, h->nspace)) {
            pmix_event_del(&pr->recv_event);
            pr->recv_ev_active = false;
        }
    }
    PMIX_WAKEUP_THREAD(&h->lock);
}

static void hold_reads_of(const char *nspace)
{
    hold_t h;

    h.nspace = nspace;
    PMIX_CONSTRUCT_LOCK(&h.lock);
    PMIX_THREADSHIFT(&h, hold_fn);
    PMIX_WAIT_THREAD(&h.lock);
    PMIX_DESTRUCT_LOCK(&h.lock);
}

static void hold_reads(void)
{
    hold_reads_of(AC_NSPACE);
}

/* A self-started tool connects again after its connection closed, before
 * the server has read the close. The rank check handles the old
 * connection as lost, and with it the tool's namespace, which held no
 * other process: the tool is accepted into a namespace of its own under
 * its name, with one entry for its rank */
static int case_tool_back_unread(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, n0 = 0;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, false, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != (reply = tool_replies(sd1))) {
        free(msg);
        fprintf(stdout, "    the first connection was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    hold_reads_of(AC_TOOLNS);
    close(sd1);
    settle(300000);
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != (reply = tool_replies(sd2))) {
        fprintf(stdout, "    the tool connecting again was refused: %s\n",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    settle(200000);
    ns = find_ns(AC_TOOLNS);
    if (NULL == ns) {
        fprintf(stdout, "    the tool's namespace is not listed\n");
        return CHILD_FAIL;
    }
    PMIX_LIST_FOREACH (info, &ns->ranks, pmix_rank_info_t) {
        if (0 == info->pname.rank) {
            ++n0;
        }
    }
    if (1 != n0) {
        fprintf(stdout, "    its namespace lists rank 0 %d times\n", n0);
        return CHILD_FAIL;
    }
    close(sd2);
    return CHILD_PASS;
}

/* A second connection for a rank. `how`: 0, while the first is live -
 * refused; 1, after the first was lost; 2, after the first finalized, its
 * socket still open; 3, after the first was lost, its close unread by the
 * server - all three accepted */
static int case_second(int how)
{
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    uint32_t index1, index2;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    if (PMIX_SUCCESS != reply || !read_u32(sd1, &index1)) {
        free(msg);
        fprintf(stdout, "    the first connection was refused: %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (1 == how || 3 == how) {
        if (3 == how) {
            hold_reads();
        }
        close(sd1);
        sd1 = -1;
        /* let the server see it go - or, with its reads held, not */
        settle(300000);
    } else if (2 == how && !send_finalize(sd1, index1)) {
        free(msg);
        fprintf(stdout, "    the first connection's finalize was not answered\n");
        return CHILD_FAIL;
    }
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (0 == how) {
        if (PMIX_ERR_EXISTS != reply || 1 != nclient_connected) {
            fprintf(stdout, "    a second connection read %s, and the host was asked %d times\n",
                    PMIx_Error_string(reply), nclient_connected);
            return CHILD_FAIL;
        }
        return CHILD_PASS;
    }
    if (PMIX_SUCCESS != reply || !read_u32(sd2, &index2)) {
        fprintf(stdout, "    a rank connecting again was refused: %s\n",
                PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (2 != nclient_connected) {
        fprintf(stdout, "    the host was asked %d times\n", nclient_connected);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

typedef int (*case_fn_t)(void);

static int run_bool_false_psec(void)
{
    return case_unknown_psec(false);
}
static int run_bool_true_psec(void)
{
    return case_unknown_psec(true);
}
static int run_host_info_client(void)
{
    return case_host_info(false);
}
static int run_host_info_tool(void)
{
    return case_host_info(true);
}
static int run_contract_errs(void)
{
    return case_contract(HOST_CALLS_BACK_THEN_ERRS);
}
static int run_contract_twice(void)
{
    return case_contract(HOST_CALLS_BACK_TWICE);
}
static int run_contract_noid(void)
{
    return case_contract(HOST_SUCCEEDS_NO_ID);
}
static int run_limit_size(void)
{
    return case_listener_limit(0);
}
static int run_limit_time(void)
{
    return case_listener_limit(1);
}
static int run_limit_cap(void)
{
    return case_listener_limit(2);
}
static int run_second_live(void)
{
    return case_second(0);
}
static int run_second_after_loss(void)
{
    return case_second(1);
}
static int run_second_after_finalize(void)
{
    return case_second(2);
}
static int run_second_close_unread(void)
{
    return case_second(3);
}

static void run_case(const char *name, case_fn_t fn)
{
    pid_t pid;
    int status, rc;
    char detail[64];

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (0 == pid) {
        alarm(30);
        rc = fn();
        /* no finalize: the server would wait on peers this test never runs */
        fflush(stdout);
        _exit(rc);
    }
    if (0 > pid || pid != waitpid(pid, &status, 0)) {
        report(name, 0, "fork/wait failed");
    } else if (WIFSIGNALED(status)) {
        snprintf(detail, sizeof(detail), "server died on signal %d", WTERMSIG(status));
        report(name, 0, detail);
    } else if (CHILD_SETUP == WEXITSTATUS(status)) {
        report(name, 0, "test setup failed");
    } else if (CHILD_SKIP == WEXITSTATUS(status)) {
        fprintf(stdout, "  SKIP: %s\n", name);
    } else {
        report(name, CHILD_PASS == WEXITSTATUS(status), "see above");
    }
}

/* Hold the server's progress thread for half a second, so that what a
 * case does meanwhile is all waiting when it next runs */
typedef struct {
    pmix_event_t ev;
} progress_hold_t;
static volatile bool progress_held = false;
static void hold_progress_cb(int sd, short args, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(sd, args, cbdata);
    progress_held = true;
    usleep(500000);
}
static void hold_progress(void)
{
    static progress_hold_t hold;

    progress_held = false;
    PMIX_THREADSHIFT(&hold, hold_progress_cb);
    WAIT_FOR(progress_held);
}

/* A server finalized while the host decides on a connection tells the
 * peer it cannot reach it, and closes the connection. The host answers
 * afterwards, and nothing comes of that. `late`: the server had stopped
 * waiting for the answer before it was finalized, and had told the peer so.
 * `answered`: the host answered in time, but the server was finalized
 * before it acted on that */
static int finalize_undecided(bool tool, bool late, bool answered)
{
    char *msg;
    size_t sz;
    int sd = -1, n;
    uint32_t u32;
    pmix_status_t want = PMIX_ERR_UNREACH;

    if (late) {
        setenv("PMIX_MCA_ptl_base_handshake_wait_time", "1", 1);
        want = PMIX_ERR_TIMEOUT;
    }
    host_mode = tool ? HOST_DEFERS_TOOLS : HOST_DEFERS;
    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid())) {
        return CHILD_SETUP;
    }
    msg = build_ack(tool ? PMIX_TOOL_GIVEN_ID : PMIX_SIMPLE_CLIENT, tool ? AC_TOOLNS : AC_NSPACE,
                    0, "native", NULL, false, &sz);
    if (!open_ack(msg, sz, &sd)) {
        return CHILD_SETUP;
    }
    free(msg);
    for (n = 0; n < 100 && 0 == ndeferred + ndeferred_tools; n++) {
        usleep(20000);
    }
    if (1 != ndeferred + ndeferred_tools) {
        return CHILD_SETUP;
    }
    if (late) {
        /* the time it was given, and the grace after that */
        settle(3500000);
    }
    if (answered) {
        hold_progress();
        if (tool) {
            answer_tool(0, PMIX_SUCCESS, NULL);
        } else {
            deferred_cb[0](PMIX_SUCCESS, deferred_cbdata[0]);
        }
    }
    if (PMIX_SUCCESS != PMIx_server_finalize()) {
        return CHILD_SETUP;
    }
    if (!answered) {
        if (!read_u32(sd, &u32) || want != (pmix_status_t) u32) {
            fprintf(stdout, "    the peer was not told %s\n", PMIx_Error_string(want));
            return CHILD_FAIL;
        }
        if (!closes_within(sd, 1000)) {
            fprintf(stdout, "    the connection was not closed\n");
            return CHILD_FAIL;
        }
        if (tool) {
            answer_tool(0, PMIX_SUCCESS, NULL);
        } else {
            deferred_cb[0](PMIX_SUCCESS, deferred_cbdata[0]);
        }
    }
    return CHILD_PASS;
}
static int run_finalize_client(void)
{
    return finalize_undecided(false, false, false);
}
static int run_finalize_tool(void)
{
    return finalize_undecided(true, false, false);
}
static int run_finalize_client_late(void)
{
    return finalize_undecided(false, true, false);
}
static int run_finalize_tool_late(void)
{
    return finalize_undecided(true, true, false);
}
static int run_finalize_client_answered(void)
{
    return finalize_undecided(false, false, true);
}
static int run_finalize_tool_answered(void)
{
    return finalize_undecided(true, false, true);
}

/* The host is told that a process it accepted is not connected - and when
 * it is told, nothing connected has that name: the name is held until the
 * notice has been delivered. `how`:
 *   0 - a tool the host says yes to late, with a second tool of its name
 *       waiting behind it, which the host accepts at once;
 *   1 - a tool that resets its connection while the host decides, so
 *       the replies to the host's yes cannot be sent, the same;
 *   2 - a client the host says yes to late, while a second client of its
 *       rank arrives with the answer */
static int case_notice_held(int how)
{
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION, reply;
    pmix_byte_object_t blobA, blobB;
    struct linger lg = {1, 0};
    bool tool = (2 != how);
    const char *nspace = tool ? AC_TOOLNS : AC_NSPACE;
    char *msgA, *msgB;
    size_t szA, szB;
    int sdA = -1, sdB = -1;
    uint32_t u32;

    /* The second client's wait counts from its accept, and it spends
     * 0.75s of it connected before the server reads its request - the
     * pause, then the held progress thread. A second of it left that a
     * quarter-second short of a refusal on a loaded host, so it is given
     * two */
    if (0 == how) {
        setenv("PMIX_MCA_ptl_base_handshake_wait_time", "1", 1);
    } else if (2 == how) {
        setenv("PMIX_MCA_ptl_base_handshake_wait_time", "2", 1);
    }
    host_mode = tool ? HOST_DEFERS_TOOLS : HOST_DEFERS;
    max_deferred = 1;
    if (PMIX_SUCCESS != start_server(&mymodule, !tool, getuid()) || !build_blob(&blobA) ||
        !build_blob_pid(&blobB, AC_PID + 1)) {
        return CHILD_SETUP;
    }
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    if (tool) {
        msgA = build_ack(PMIX_TOOL_GIVEN_ID, nspace, 0, "native", NULL, false, &szA);
        if (!open_ack(msgA, szA, &sdA)) {
            return CHILD_SETUP;
        }
        if (0 == how) {
            reply = tool_outcome(sdA, false);
            if (PMIX_ERR_TIMEOUT != reply) {
                fprintf(stdout, "    the first tool read %s\n", PMIx_Error_string(reply));
                return CHILD_FAIL;
            }
        } else {
            settle(300000);
            setsockopt(sdA, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            close(sdA);
        }
        /* the second tool of the name waits behind the first */
        if (!open_ack(msgA, szA, &sdB)) {
            return CHILD_SETUP;
        }
        settle(300000);
        if (1 != ntool_connected) {
            fprintf(stdout, "    the second tool was put to the host before the first was "
                            "answered\n");
            return CHILD_FAIL;
        }
        answer_tool(0, PMIX_SUCCESS, NULL);
        reply = tool_outcome(sdB, false);
        free(msgA);
    } else {
        msgA = build_ack(PMIX_SIMPLE_CLIENT, nspace, 0, "native", &blobA, false, &szA);
        msgB = build_ack(PMIX_SIMPLE_CLIENT, nspace, 0, "native", &blobB, false, &szB);
        if (!open_ack(msgA, szA, &sdA) || !read_u32(sdA, &u32)) {
            return CHILD_SETUP;
        }
        if (PMIX_ERR_TIMEOUT != (pmix_status_t) u32) {
            fprintf(stdout, "    the first client read %s\n",
                    PMIx_Error_string((pmix_status_t) u32));
            return CHILD_FAIL;
        }
        if (!connect_server(&sdB)) {
            return CHILD_SETUP;
        }
        settle(200000);
        /* the second client's request and the host's late yes reach the
         * server together */
        hold_progress();
        if ((ssize_t) szB != write(sdB, msgB, szB)) {
            return CHILD_SETUP;
        }
        deferred_cb[0](PMIX_SUCCESS, deferred_cbdata[0]);
        reply = read_u32(sdB, &u32) ? (pmix_status_t) u32 : PMIX_ERR_UNREACH;
        if (PMIX_SUCCESS == reply && !read_u32(sdB, &u32)) {
            reply = PMIX_ERR_UNREACH;
        }
        free(msgA);
        free(msgB);
    }
    /* past the window a lost-connection event is gathered in */
    settle(1500000);
    if (2 != how && PMIX_SUCCESS != reply) {
        fprintf(stdout, "    the second tool read %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (2 == how && PMIX_SUCCESS != reply && PMIX_ERR_EXISTS != reply) {
        fprintf(stdout, "    the second client read %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    if (1 != nlost || !PMIx_Check_nspace(lost_source.nspace, nspace) || 0 != lost_source.rank) {
        fprintf(stdout, "    the host was told of %d lost connections (last %s:%u)\n", nlost,
                lost_source.nspace, lost_source.rank);
        return CHILD_FAIL;
    }
    if (0 != live_at_lost) {
        fprintf(stdout, "    the notice reached the host while %d live connection(s) had the "
                        "name\n",
                live_at_lost);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}
static int run_notice_late_tool(void)
{
    return case_notice_held(0);
}
static int run_notice_gone_tool(void)
{
    return case_notice_held(1);
}
static int run_notice_late_client(void)
{
    return case_notice_held(2);
}

/* A second connection for a connected rank, from the same process, that
 * fails before the server can answer it: the first is left as it was, and
 * the host hears nothing */
static int case_second_fails(void)
{
    pmix_status_t code = PMIX_ERR_LOST_CONNECTION, reply;
    pmix_byte_object_t blob;
    struct linger lg = {1, 0};
    struct pollfd pfd;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1, npeers, live;
    uint32_t index;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    PMIx_Register_event_handler(&code, 1, NULL, 0, lost_handler, NULL, NULL);
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    if (PMIX_SUCCESS != reply || !read_u32(sd1, &index)) {
        return CHILD_SETUP;
    }
    settle(100000);
    /* the new connection's request and its reset reach the server together */
    hold_progress();
    if (!open_ack(msg, sz, &sd2)) {
        return CHILD_SETUP;
    }
    free(msg);
    setsockopt(sd2, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(sd2);
    settle(1500000);
    if (0 != nlost) {
        fprintf(stdout, "    the host was told of %d lost connections\n", nlost);
        return CHILD_FAIL;
    }
    npeers = rank_peers(AC_NSPACE, 0, &live);
    if (1 != npeers || 1 != live) {
        fprintf(stdout, "    the rank has %d peers and counts %d live processes\n", npeers,
                live);
        return CHILD_FAIL;
    }
    pfd.fd = sd1;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (0 != poll(&pfd, 1, 0)) {
        fprintf(stdout, "    the earlier connection was closed\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A rank that connected and finalized leaves a tombstone at its clients
 * slot and goes on pointing at it. It reconnects, the server reads the
 * request and asks the host, but the socket resets before the host's yes
 * returns - so the accept fails after the tombstone has been reclaimed
 * and the slot emptied. The rank must no longer name that slot: the next
 * connection takes it, and a rank left pointing there would reach
 * through to a stranger. */
static int case_stale_peerid_cleared(void)
{
    pmix_byte_object_t blob;
    struct linger lg = {1, 0};
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    char *msg;
    size_t sz;
    int sd = -1, far, n;
    uint32_t index;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    /* connect and finalize, leaving a tombstone the rank still points at */
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd);
    if (PMIX_SUCCESS != reply || !read_u32(sd, &index) || !send_finalize(sd, index)) {
        free(msg);
        free(blob.bytes);
        return CHILD_SETUP;
    }
    close(sd);
    sd = -1;
    settle(300000);
    ns = find_ns(AC_NSPACE);
    info = (NULL == ns) ? NULL : (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
    if (NULL == info) {
        free(msg);
        free(blob.bytes);
        return CHILD_SETUP;
    }
    /* reconnect with the host holding its answer, so the server has read
     * the request (and reclaimed the tombstone) by the time the answer
     * comes. Reset the socket while the answer is held, so the index-send
     * that follows the yes fails. */
    host_mode = HOST_DEFERS;
    if (!open_ack(msg, sz, &sd)) {
        free(msg);
        free(blob.bytes);
        return CHILD_SETUP;
    }
    free(msg);
    free(blob.bytes);
    WAIT_FOR(0 != ndeferred);
    if (0 == ndeferred) {
        fprintf(stdout, "    the host was not asked about the reconnect\n");
        return CHILD_FAIL;
    }
    far = server_end(sd);
    if (0 > far) {
        return CHILD_SETUP;
    }
    setsockopt(sd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(sd);
    sd = -1;
    /* the reset may take a moment to get there. An answer before it does
     * has the client accepted, and then lost: the rank is right to point at
     * its slot then */
    WAIT_FOR(pmix_ptl_base_sd_closed(far));
    if (!pmix_ptl_base_sd_closed(far)) {
        fprintf(stdout, "    the reset did not reach the server\n");
        return CHILD_SETUP;
    }
    for (n = 0; n < ndeferred; n++) {
        deferred_cb[n](PMIX_SUCCESS, deferred_cbdata[n]);
    }
    settle(500000);
    if (-1 != info->peerid) {
        fprintf(stdout, "    the rank still points at slot %d after a failed reconnect\n",
                info->peerid);
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* Deregistering a rank acts only on a peer that is the rank's. A rank
 * whose peerid names a slot now occupied by another namespace's peer (a
 * tool here) must not reach through to it: deregistering the rank leaves
 * that peer connected. The stale peerid is set directly, standing in for
 * a slot the rank was left pointing at and another connection reused. */
static int case_remove_client_foreign(void)
{
    pmix_namespace_t *ns;
    pmix_rank_info_t *info;
    pmix_peer_t *tool = NULL;
    pmix_nspace_t nsname;
    char *msg;
    size_t sz;
    int sd = -1, n, slot = -1;
    pmix_status_t reply;

    if (PMIX_SUCCESS != start_server(&mymodule, true, getuid())) {
        return CHILD_SETUP;
    }
    /* a tool of its own namespace connects and becomes a peer */
    msg = build_ack(PMIX_TOOL_GIVEN_ID, AC_TOOLNS, 0, "native", NULL, false, &sz);
    reply = send_ack(msg, sz, &sd);
    free(msg);
    if (PMIX_SUCCESS != reply || PMIX_SUCCESS != tool_replies(sd)) {
        return CHILD_SETUP;
    }
    settle(200000);
    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pmix_peer_t *pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients,
                                                                      n);
        if (NULL != pr && NULL != pr->info && PMIx_Check_nspace(pr->info->pname.nspace,
                                                                AC_TOOLNS)) {
            tool = pr;
            slot = n;
            break;
        }
    }
    if (NULL == tool || 0 > slot) {
        fprintf(stdout, "    the tool did not take a clients slot\n");
        return CHILD_FAIL;
    }
    /* point a registered client rank at the tool's slot, as a failed
     * reconnect once left it, then deregister that rank's namespace */
    ns = find_ns(AC_NSPACE);
    info = (NULL == ns) ? NULL : (pmix_rank_info_t *) pmix_list_get_first(&ns->ranks);
    if (NULL == info) {
        return CHILD_SETUP;
    }
    info->peerid = slot;
    PMIX_LOAD_NSPACE(nsname, AC_NSPACE);
    PMIx_server_deregister_nspace(nsname, NULL, NULL);
    settle(500000);
    if (tool != (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, slot) ||
        tool->finalized || tool->closed || 0 > tool->sd) {
        fprintf(stdout, "    the tool's connection was disturbed by deregistering the client\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}

/* A process whose finalize the host has yet to answer still holds its
 * rank: a second connection from it is refused, its finalize is counted
 * once, and every local process of the job finalizing is noticed */
static int case_finalizing_holds(void)
{
    pmix_byte_object_t blob;
    pmix_namespace_t *ns;
    pmix_nspace_t nsname;
    pmix_status_t reply;
    char *msg;
    size_t sz;
    int sd1 = -1, sd2 = -1;
    uint32_t index1;

    if (PMIX_SUCCESS != start_server(&finmodule, true, getuid()) || !build_blob(&blob)) {
        return CHILD_SETUP;
    }
    msg = build_ack(PMIX_SIMPLE_CLIENT, AC_NSPACE, 0, "native", &blob, false, &sz);
    reply = send_ack(msg, sz, &sd1);
    if (PMIX_SUCCESS != reply || !read_u32(sd1, &index1)) {
        return CHILD_SETUP;
    }
    settle(100000);
    /* the finalize, which the host holds */
    if (!send_finalize_request(sd1, index1)) {
        return CHILD_SETUP;
    }
    settle(200000);
    /* the same process connects again */
    reply = send_ack(msg, sz, &sd2);
    free(msg);
    if (PMIX_ERR_EXISTS != reply) {
        fprintf(stdout, "    the second connection read %s\n", PMIx_Error_string(reply));
        return CHILD_FAIL;
    }
    /* the host answers the finalize */
    finalize_cb(PMIX_SUCCESS, finalize_cbdata);
    settle(200000);
    close(sd1);
    settle(300000);
    ns = find_ns(AC_NSPACE);
    if (NULL == ns || ns->nfinalized != ns->nlocalprocs) {
        fprintf(stdout, "    the job counts %zu finalized of %zu local processes\n",
                (NULL == ns) ? 0 : ns->nfinalized, (NULL == ns) ? 0 : ns->nlocalprocs);
        return CHILD_FAIL;
    }
    PMIX_RETAIN(ns);
    PMIX_LOAD_NSPACE(nsname, AC_NSPACE);
    PMIx_server_deregister_nspace(nsname, NULL, NULL);
    settle(300000);
    if (!ns->local_app_fini_fired) {
        fprintf(stdout, "    every local process finalizing was not noticed\n");
        return CHILD_FAIL;
    }
    return CHILD_PASS;
}


static int scratch_rm(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    PMIX_HIDE_UNUSED_PARAMS(st, flag, ftw);
    return remove(path);
}

static void scratch_done(void)
{
    if ('\0' != scratch[0]) {
        (void) nftw(scratch, scratch_rm, 16, FTW_DEPTH | FTW_PHYS);
    }
}

static bool scratch_start(void)
{
    const char *base = getenv("TMPDIR");

    snprintf(scratch, sizeof(scratch), "%s/pmix_ut.XXXXXX", (NULL == base) ? "/tmp" : base);
    if (NULL == mkdtemp(scratch)) {
        scratch[0] = '\0';
        return false;
    }
    setenv("TMPDIR", scratch, 1);
    atexit(scratch_done);
    return true;
}

int main(int argc, char **argv)
{
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);
#if PMIX_ENABLE_LEGACY_CLIENTS
    /* these cases are about the TCP listener, which a server opens for
     * clients and tools of earlier releases */
    setenv("PMIX_MCA_ptl_base_legacy_clients", "1", 1);
#else
    fprintf(stdout, "this PMIx takes no clients or tools of earlier releases, so a "
                    "server has no TCP listener for these cases\n");
    return 77;
#endif
#if !PMIX_UTIL_HAVE_GETPID_TCP
    fprintf(stdout, "a server here cannot find the process holding a TCP connection, so it "
                    "takes no client or tool of an earlier release\n");
    return 77;
#endif
    if (!scratch_start()) {
        fprintf(stderr, "could not make a scratch directory\n");
        return 1;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stdout, "\n=== how a server accepts a connection ===\n\n");
    /* the credential here is psec/native's, so select it */
    setenv("PMIX_MCA_psec", "native", 1);
    memset(&tool_answer, 0, sizeof(tool_answer));

    run_case("a client naming an unregistered namespace is refused PMIX_ERR_INVALID_CRED, as "
             "one with a wrong token is", case_unknown_nspace);
    run_case("a client naming an unregistered rank is refused PMIX_ERR_INVALID_CRED, as one "
             "with a wrong token is", case_unknown_rank);
    run_case("a client of a registered rank whose namespace the host has not registered is "
             "refused PMIX_ERR_INVALID_CRED", case_nspace_not_registered);
    run_case("a client asking for a missing security module is told so", run_bool_false_psec);
    run_case("a tool asking for a missing security module is told so", run_bool_true_psec);
    run_case("a connect-ack cut short is refused with a status", case_truncated);
    run_case("a client the host refuses is told the host's reason", case_host_refuses);
    run_case("a tool needing an identity no host can give is told so", case_tool_no_upcall);
    run_case("a client the host refuses changes nothing shared", case_refused_changes_nothing);
    run_case("a refused second connection leaves the rank on its live one",
             case_refused_second);
    run_case("a tool joining a known namespace neither renames it nor duplicates a rank",
             case_tool_joins);
    run_case("a client is given to the host with its credential type and pid, its own uid "
             "claim ignored",
             run_host_info_client);
    run_case("a tool is given to the host with its credential type", run_host_info_tool);
    run_case("a client's real uid and gid that are not numbers are not given to the host",
             run_real_ids_client);
    run_case("a client's real uid and gid are given to the host, past copies that are not "
             "numbers",
             run_real_ids_client_good);
    run_case("a tool's real uid and gid that are not numbers are not given to the host",
             run_real_ids_tool);
    run_case("a tool's real uid and gid are given to the host, past copies that are not "
             "numbers",
             run_real_ids_tool_good);
    run_case("a server without tool support refuses a tool before the host is asked",
             case_no_tool_support);
    run_case("a scheduler whose host passes no PMIX_SERVER_TOOL_SUPPORT takes tools",
             run_scheduler_takes_tools);
    run_case("a system controller whose host passes no PMIX_SERVER_TOOL_SUPPORT takes tools",
             run_sysctrlr_takes_tools);
    run_case("a scheduler told PMIX_SERVER_TOOL_SUPPORT false fails to initialize",
             run_scheduler_no_tools);
    run_case("a system controller told PMIX_SERVER_TOOL_SUPPORT false fails to initialize",
             run_sysctrlr_no_tools);
    run_case("a client on the local transport is the kernel's uid, gid and pid",
             run_local_identity_client);
    run_case("a tool on the local transport is the kernel's uid, gid and pid",
             run_local_identity_tool);
    run_case("a client on the local transport claiming another user's uid is refused",
             case_local_claim);
    run_case("a client on the local transport with another uid's munge credential and its "
             "rank's token is refused before the host is asked", case_local_munge_other);
    run_case("a client over TCP presenting another process's munge credential is refused",
             case_tcp_munge_other);
    run_case("a client on the local transport has its process's groups recorded",
             run_local_groups_client);
    run_case("a tool on the local transport claiming one of its process's groups acts "
             "under its effective gid",
             run_local_groups_tool_held);
    run_case("a tool on the local transport claiming a gid its process does not hold acts "
             "under its effective gid",
             run_local_groups_tool_not_held);
    run_case("a peer offering no security method the server uses is refused",
             case_offer_no_method);
    run_case("the server's highest-priority security method the peer offers is chosen",
             case_offer_security);
    run_case("a new namespace's wire format and datastore are the peer's first the server "
             "has, with its buffer type", case_offer_first_preference);
    run_case("a later peer of a namespace gets its wire format and buffer type, or is refused",
             case_offer_namespace_wire);
    run_case("a peer on the local transport naming a rank of a namespace registered as another "
             "uid is answered as one naming a rank or namespace not registered",
             case_offer_other_rank);
    run_case("a client over TCP naming a rank of a namespace registered as another uid is "
             "answered as one naming a rank not registered",
             case_tcp_other_rank);
    run_case("a peer on the local transport offering gds/shmem3 is given it",
             case_local_gets_shmem3);
    run_case("a local client told shmem3 whose namespace switches to hash is still taken",
             case_local_switch_mid_handshake);
    run_case("a client over TCP naming gds/shmem3 is given another datastore",
             case_tcp_not_shmem3);
    run_case("a client over TCP cannot switch its namespace to gds/shmem3",
             case_tcp_fallback_not_shmem3);
    run_case("a client over TCP of a namespace on gds/shmem3 is refused",
             case_tcp_refused_by_shmem3);
    run_case("a tool over TCP naming a rank of a namespace on gds/shmem3 is refused",
             case_tcp_tool_refused_by_shmem3);
    run_case("an offer with too many names, or too long a name, is refused",
             case_offer_oversized);
    run_case("a client whose connection closes while its process runs on is lost at once",
             case_closed_is_lost);
    run_case("a live client on the local socket is not taken over by a pid sent over TCP",
             case_live_local_tcp_pid);
    run_case("a tool that disconnects is lost at once", case_tool_lost);
    run_case("a client the server drops is lost at once", case_server_drop_lost);
    run_case("a message past bfrops_base_max_unpack_size is refused by the transport",
             case_ceiling_drop_lost);
    run_case("a tool naming the server's keys twice has the host given the server's alone",
             case_tool_dup_keys);
#if PMIX_ENABLE_LEGACY_CLIENTS
    run_case("a tool whose process the server may not look for is taken with no pid",
             case_tool_denied_pid);
    run_case("a client of this release is accepted while the process of a legacy peer is "
             "looked for",
             case_search_concurrent);
    run_case("the owner of a TCP connection is looked up on the search thread, for no more "
             "peers than the cap at once", case_owner_search);
    run_case("a legacy tool refused once its process was looked for makes way for one of "
             "its name",
             case_search_makes_way);
    run_case("a server finalized during searches for legacy peers' processes finishes "
             "only the one under way",
             case_search_finalize);
    run_case("a legacy tool whose wait is over before it is looked for is refused "
             "PMIX_ERR_TIMEOUT",
             case_search_timeout);
    run_case("a legacy tool that goes before it is looked for is not looked for",
             case_search_gone);
#endif
    run_case("a connect-ack too large to accept is refused with a status", run_limit_size);
    run_case("a connect-ack that does not arrive in time is refused with a status",
             run_limit_time);
    run_case("a connection pushed out at the cap is told so", run_limit_cap);
    run_case("a client the host deregisters as it accepts is refused, and reported lost",
             case_client_rank_dereg);
    run_case("a tool whose rank the host deregisters during the up-call is refused",
             case_tool_rank_dereg);
    run_case("of two connections waiting on the host, the second is refused",
             case_both_waiting);
    run_case("a bad credential is refused as such before its info blob is read",
             case_badcred_bad_blob);
    run_case("a tool the host accepts without an identity is refused", case_tool_no_identity);
    run_case("a v2.1 tool is sent the replies its reader takes", case_legacy_tool);
    run_case("a connect-ack whose version is not a version is refused", case_bad_version);
    run_case("a connect-ack naming major 263 is refused, not read as 7", run_wide_major);
    run_case("a connect-ack naming release 256 is refused, not read as 0", run_wide_release);
    run_case("a connect-ack naming 255.255.255 is refused, not read as the wildcard",
             run_wildcard_version);
    run_case("an accepted tool counts as a live process on its rank", case_tool_counted);
    run_case("a host that calls back and then returns an error refuses with the error",
             run_contract_errs);
    run_case("a host that calls back twice accepts the client once", run_contract_twice);
    run_case("a tool up-call that succeeds with no identity refuses the tool", run_contract_noid);
    run_case("a second connection for a live rank is refused before the host is asked",
             run_second_live);
    run_case("a rank whose connection was lost can connect again", run_second_after_loss);
    run_case("a rank whose connection finalized can connect again", run_second_after_finalize);
    run_case("a rank whose lost connection's close is unread can connect again",
             run_second_close_unread);
    run_case("a tool naming a rank a live tool holds is refused before the host is asked",
             run_tool_second_tool);
    run_case("a tool naming a connected client's rank is refused before the host is asked",
             run_tool_second_client);
    run_case("a client whose rank a tool has taken is refused before the host is asked",
             run_client_second_tool);
    run_case("a tool naming a connected client's rank is told the rank is taken, whatever "
             "the client's wire format",
             run_tool_second_client_format);
    run_case("a tool bringing its own identity that names no namespace or rank is refused",
             case_tool_names_nobody);
    run_case("a tool-client naming a rank not registered in its own user's namespace is "
             "refused before the host is asked",
             run_new_rank_own);
    run_case("a refused tool-client leaves nothing behind: the host registers the rank as "
             "the tool's uid",
             run_register_held_own);
    run_case("a refused tool-client leaves nothing behind: the host registers the rank as "
             "another uid",
             run_register_held_other);
    run_case("a tool-client naming a rank not registered in another user's namespace is "
             "refused before the host is asked",
             run_new_rank_other);
    run_case("a nameless v5.0 tool on a client's rank is named by the host", run_nameless_v50);
    run_case("a client presenting its rank's token is taken", run_token_right);
    run_case("a client presenting another token is refused before the host is asked",
             run_token_wrong);
    run_case("a client presenting no token is refused before the host is asked",
             run_token_none);
    run_case("a client naming a rank registered but not yet prepared is refused before the "
             "host is asked",
             run_token_unprepared);
    run_case("a tool on a client's rank presenting no token is refused before the host is asked",
             run_token_tool_none);
    run_case("a tool on a client's rank presenting its token is taken, and the host is not "
             "given it",
             run_token_tool_right);
    run_case("a client of this release over TCP is told to use the local socket",
             run_token_tcp_none);
    run_case("...even presenting its token",
             run_token_tcp_right);
    run_case("a client of an earlier release over TCP, with no token to present, is taken "
             "with the token in its process's environment",
             run_token_tcp_earlier);
#if PMIX_ENABLE_LEGACY_CLIENTS
    run_case("...and refused with none there", run_token_tcp_earlier_none);
    run_case("...and refused with the token there under another server's name",
             run_token_tcp_earlier_other_server);
    run_case("...and refused with another token there", run_token_tcp_earlier_wrong);
    run_case("...and refused when its process is not found within "
             "ptl_base_legacy_search_max_fds descriptors",
             run_token_tcp_earlier_limit);
#endif
    run_case("a client declaring an earlier release on the local socket is refused",
             run_earlier_local);
    run_case("a tool of this release on a client's rank over TCP is told the same",
             run_token_tcp_tool_none);
    run_case("a rank's token is bound to the first client's pid, which connects with it again",
             run_token_pid_same);
    run_case("a client presenting the token from another pid is refused before the host is asked",
             run_token_pid_other);
    run_case("...after the first process finalized too: a disconnect leaves the binding",
             run_token_pid_finalized);
    run_case("a tool on a bound rank is taken from the bound pid, and refused from another",
             run_token_pid_tool);
    run_case("a tool on the rank while a client of it is live is refused as a second "
             "connection",
             run_token_tool_live);
    run_case("a tool connecting first leaves the token for the first client to bind",
             run_token_tool_first);
    run_case("the rank prepared again: another pid connects with the new token, the old "
             "is refused",
             run_token_pid_prepared);
    run_case("the rank deregistered, registered and prepared again: another pid connects",
             run_token_pid_replaced);
    run_case("the rank registered again: another pid connects with the token it kept",
             run_token_pid_registered);
    run_case("a client of this release is bound by its pid alone, not when it started",
             run_token_pid_restarted);
    run_case("a server taking no legacy clients refuses a v5.0 client", run_legacy_refused_client);
    run_case("a server taking no legacy clients refuses a v5.0 tool", run_legacy_refused_tool);
    run_case("a nameless v5.0 launcher on a client's rank is named by the host",
             run_nameless_launcher);
    run_case("tools of this release naming a namespace and no valid rank keep it, and read "
             "back ranks 0 and 1",
             run_named_no_rank_local);
    run_case("...and one naming the host's job is refused before the host is asked",
             run_named_no_rank_host_job);
    run_case("a tool of an earlier release naming a namespace and no valid rank is given "
             "rank 0, and reads no rank",
             run_named_no_rank_earlier);
    run_case("a tool-client of an earlier release with no valid rank is taken as a tool that "
             "named itself",
             run_named_no_rank_tool_client);
    run_case("...and one naming the host's job is refused before the host is asked",
             run_named_no_rank_tool_client_job);
    run_case("the host is told a scheduler is one, from its connect flag alone",
             run_role_scheduler);
    run_case("the host is told no role a plain tool's own info claims", run_role_tool);
    run_case("the host is told a launcher is one, and not the scheduler its info claims",
             run_role_launcher);
    run_case("a tool on a client's rank that finalizes leaves the rank to the next",
             case_tool_client_retired);
    run_case("a client connecting from its rank's pid is refused", run_same_pid_client);
    run_case("a client connecting from another pid is refused", run_other_pid_client);
    run_case("a tool from a client's pid does not take the client's rank over",
             case_same_pid_other_kind);
    run_case("a tool connecting from its rank's pid is refused", run_same_pid_tool);
    run_case("of two tools of one name, the host is asked once and the second refused",
             run_queue_same_name);
    run_case("of two launched tools of one name, the host is asked once and the second "
             "refused",
             run_queue_same_launched);
    run_case("a tool the host refuses makes way for the next, which may be accepted",
             run_queue_after_refusal);
    run_case("tools of different names are put to the host together", run_queue_other_names);
    run_case("tools waiting on the host have a cap of their own, and a further one is refused",
             case_tool_cap);
    run_case("tools waiting on the host do not count toward the listener's cap",
             case_tool_cap_listener);
    run_case("a uid other than the server's and root's may have a quarter of the waiting "
             "tools, and a further one is refused",
             case_tool_uid_share);
    run_case("tools of users other than the host's hold at most three quarters of the "
             "waiting-tool cap, and a tool of the server's uid still gets in",
             case_tool_foreign_reserve);
    run_case("a tool of the uid the host named as PMIX_USERID, or of root's, is put to the "
             "host without PMIX_SERVER_ALLOW_FOREIGN_TOOLS; one of another uid is refused",
             case_tool_host_user);
#if PMIX_ENABLE_LEGACY_CLIENTS
    run_case("a tool refused for its uid over TCP has no group looked up", case_foreign_no_lookup);
#endif
    run_case("a tool refused for its uid on the local socket has its credential unread",
             case_foreign_cred_unread);
    run_case("the uid the host named as PMIX_USERID is held to the waiting-tool cap alone, "
             "as root and the server's own uid are",
             case_tool_host_user_share);
    run_case("each time the tool queue is run, it is passed over once", case_tool_queue_scan);
    run_case("connections still sending their connect-ack hold no more than "
             "ptl_base_max_pending_bytes between them, the oldest are dropped to make "
             "room, and a client still connects",
             case_pending_bytes);
    run_case("a client the host is deciding on at finalize is told, and the host's answer "
             "after that does nothing", run_finalize_client);
    run_case("and a tool", run_finalize_tool);
    run_case("and a client the server had stopped waiting on",
             run_finalize_client_late);
    run_case("and a tool it had stopped waiting on", run_finalize_tool_late);
    run_case("a client whose accepted answer is not acted on before finalize is released",
             run_finalize_client_answered);
    run_case("and a tool so answered", run_finalize_tool_answered);
    run_case("at the pending-connection cap, the oldest connection of the user with the most "
             "is dropped, and not another user's", case_pending_by_user);
    run_case("at the pending-byte limit too", case_pending_bytes_by_user);
    run_case("at the pending-connection cap, a client whose offer was answered is not the "
             "oldest", case_offer_not_oldest);
    run_case("over TCP, a connect-ack naming a buffer type the server does not use is refused",
             case_tcp_buffer_type);
    run_case("a self-started tool connecting again before the server read its close is "
             "accepted, in a namespace of its own",
             case_tool_back_unread);
    run_case("a tool the host names into another user's new namespace is refused",
             case_tool_joins_other_user);
    run_case("a self-named tool whose name the host registers meanwhile, with no ranks, is "
             "refused and leaves the job to the host",
             run_self_named_job_noranks);
    run_case("a self-named tool whose name the host registers meanwhile, with another "
             "user's rank, is refused and leaves the job to the host",
             run_self_named_job_other);
    run_case("a tool the host names into a namespace it registers meanwhile, with no ranks, "
             "joins it",
             case_host_named_joins_registered);
    run_case("a self-named tool on an unregistered rank of a host's job is refused before "
             "the host is asked",
             case_self_named_host_job_rank);
    run_case("a tool whose name the host gives another meanwhile is refused",
             run_queue_assigned_name);
    run_case("a waiting tool that goes away is never put to the host", run_queue_gone);
    run_case("a waiting tool whose name the host gives another is refused at once",
             run_queue_conflict_at_once);
    run_case("a client the host answers late is refused, and a late yes is reported lost",
             run_late_client);
    run_case("a tool the host answers late is refused, holding its name until the answer",
             run_late_tool);
    run_case("a late no is followed by nothing", run_late_no);
    run_case("a client that goes before the host says yes is reported lost", run_gone_client);
    run_case("a tool that goes before the host says yes is reported lost", run_gone_tool);
    run_case("a tool that waited for a tool of its name gives the host what is left of its "
             "wait",
             run_wait_left);
    run_case("a tool whose wait is over is refused without the host being asked",
             run_wait_over);
    run_case("a late yes for a tool reaches the host before a tool of its name connects",
             run_notice_late_tool);
    run_case("a yes for a tool that reset reaches the host before a tool of its name connects",
             run_notice_gone_tool);
    run_case("a late yes for a client reaches the host before a client of its rank connects",
             run_notice_late_client);
    run_case("a second connection that fails leaves the process its connection, and the host "
             "unaware",
             case_second_fails);
    run_case("a process whose finalize is unanswered holds its rank, and is counted once",
             case_finalizing_holds);
    run_case("a rank whose reconnect fails no longer points at the freed clients slot",
             case_stale_peerid_cleared);
    run_case("deregistering a rank leaves another namespace's peer in a reused slot connected",
             case_remove_client_foreign);

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
