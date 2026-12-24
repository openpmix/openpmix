/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * A tool and the servers other than its primary.
 *
 * A tool can be attached to several servers, each with its own wire
 * format (bfrops module and buffer type), chosen when its connection was
 * made. A tool with no primary at all - PMIX_TOOL_DO_NOT_CONNECT - has
 * itself as its primary.
 *
 * Events: the tool comes up with PMIX_TOOL_DO_NOT_CONNECT and puts an
 * event through its own receive path (PMIX_PTL_TAG_NOTIFY) as though a
 * server it connected to had sent it. First from a server whose wire
 * format is the primary's, then from one whose buffer type differs (and
 * whose bfrops module does too, where an earlier one is built). The
 * tool's handler must see both, with the info the event carried.
 *
 * Large events: an event the tool raises for itself is kept for handlers
 * registered later, unless it is larger than what is kept of all events
 * together. It reaches the handlers there are in either case.
 *
 * Attaching: the same tool then attaches to a real server (the parent
 * process) without asking for it as its primary. It must still report
 * itself not connected, since its primary is still itself; once it makes
 * that server its primary with PMIx_tool_set_server, it is connected.
 *
 * Passing on: an event from another server, of a range that reaches past
 * the node, runs the tool's handlers and goes no further: the tool's
 * primary does not get it, though it does get one the tool raises after.
 *
 * Job data: a tool takes job data for its own namespace alone. A second
 * tool's server answers its request with another namespace's name, and
 * the tool's init fails with PMIX_ERR_INVALID_VAL.
 *
 * Datastore: a tool offers its server the hash datastore and no other,
 * and refuses a choice of another. A third tool connects to a socket of
 * ours, which reads the offer and chooses shmem3.
 *
 * Each tool runs in a forked child. The first reports its own cases and
 * exits with the number that failed; the others hand back what their init
 * returned.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"

#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_NSPACE "tool-servers-server"
#define OTHER_NSPACE "tool-servers-other"
#define EV_KEY       "tool.servers.key"
#define CODE_SAME    (PMIX_EXTERNAL_ERR_BASE - 31)
#define CODE_OTHER   (PMIX_EXTERNAL_ERR_BASE - 32)
#define CODE_PASSED  (PMIX_EXTERNAL_ERR_BASE - 33)
#define CODE_OWN     (PMIX_EXTERNAL_ERR_BASE - 34)

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed, const char *detail)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s (%s)\n", name, detail);
        ++nfail;
    }
}

/* ---------- putting a message on our own receive path ---------- */

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
} barrier_t;
static PMIX_CLASS_INSTANCE(barrier_t, pmix_object_t, NULL, NULL);

static void barrier_cb(int sd, short args, void *cbdata)
{
    barrier_t *b = (barrier_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_WAKEUP_THREAD(&b->lock);
}

/* everything already posted to the progress thread has run */
static void progress_barrier(void)
{
    barrier_t *b = PMIX_NEW(barrier_t);

    PMIX_CONSTRUCT_LOCK(&b->lock);
    PMIX_THREADSHIFT(b, barrier_cb);
    PMIX_WAIT_THREAD(&b->lock);
    PMIX_DESTRUCT_LOCK(&b->lock);
    PMIX_RELEASE(b);
}

/* hand "payload" to our receive path as a message "peer" sent on "tag" -
 * where a message read off that peer's socket goes */
static void deliver(pmix_peer_t *peer, pmix_ptl_tag_t tag, pmix_buffer_t *payload)
{
    pmix_ptl_recv_t *msg;
    size_t nbytes = 0;

    msg = PMIX_NEW(pmix_ptl_recv_t);
    PMIX_RETAIN(peer);
    msg->peer = peer;
    msg->hdr.tag = tag;
    PMIX_UNLOAD_BUFFER(payload, msg->data, nbytes);
    msg->hdr.nbytes = (uint32_t) nbytes;
    PMIX_RELEASE(payload);
    PMIX_THREADSHIFT(msg, pmix_ptl_base_process_msg);
    progress_barrier();
}

/* a server we connected to, speaking the given wire format */
static pmix_peer_t *server_peer(const char *nspace, pmix_bfrops_module_t *bfrops,
                                pmix_bfrop_buffer_type_t type)
{
    pmix_peer_t *p = PMIX_NEW(pmix_peer_t);
    pmix_namespace_t *me = pmix_globals.mypeer->nptr;

    p->nptr = PMIX_NEW(pmix_namespace_t);
    p->nptr->nspace = strdup(nspace);
    p->nptr->compat.bfrops = bfrops;
    p->nptr->compat.type = type;
    p->nptr->compat.psec = me->compat.psec;
    p->nptr->compat.gds = me->compat.gds;
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nspace);
    p->info->pname.rank = 0;
    PMIX_SET_PEER_TYPE(p, PMIX_PROC_SERVER);
    p->upstream = true;
    return p;
}

static pmix_buffer_t *event_msg(pmix_peer_t *server, pmix_status_t code, const char *value,
                                pmix_data_range_t range)
{
    pmix_buffer_t *msg = PMIX_NEW(pmix_buffer_t);
    pmix_cmd_t cmd = PMIX_NOTIFY_CMD;
    pmix_proc_t source;
    pmix_info_t info;
    size_t ninfo = 1;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&source, server->info->pname.nspace, 0);
    PMIX_INFO_LOAD(&info, EV_KEY, value, PMIX_STRING);
    PMIX_BFROPS_PACK(rc, server, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, msg, &code, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, msg, &source, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, msg, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, msg, &info, 1, PMIX_INFO);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, msg, &range, 1, PMIX_DATA_RANGE);
    }
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(msg);
        return NULL;
    }
    return msg;
}

/* ---------- the tool's handler ---------- */

static volatile int got_same = 0;
static volatile int got_other = 0;
static volatile int got_passed = 0;
static char seen_same[64];
static char seen_other[64];

static void record(char *dst, pmix_info_t info[], size_t ninfo)
{
    size_t n;

    dst[0] = '\0';
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], EV_KEY) && PMIX_STRING == info[n].value.type &&
            NULL != info[n].value.data.string) {
            snprintf(dst, 64, "%s", info[n].value.data.string);
        }
    }
}

static void count_events(size_t evhdlr_registration_id, pmix_status_t status,
                         const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                         pmix_info_t results[], size_t nresults,
                         pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(evhdlr_registration_id, source, results, nresults);

    if (CODE_SAME == status) {
        record(seen_same, info, ninfo);
        ++got_same;
    } else if (CODE_OTHER == status) {
        record(seen_other, info, ninfo);
        ++got_other;
    } else if (CODE_PASSED == status) {
        ++got_passed;
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

static int wait_for(volatile int *count)
{
    int i;

    for (i = 0; i < 300 && 0 == *count; i++) {
        progress_barrier();
        usleep(10000);
    }
    return *count;
}

/* ---------- the cases ---------- */

static void check_event_formats(void)
{
    pmix_status_t codes[2] = {CODE_SAME, CODE_OTHER};
    pmix_namespace_t *me = pmix_globals.mypeer->nptr;
    pmix_bfrops_module_t *other_bfrops = NULL;
    pmix_bfrop_buffer_type_t other_type;
    pmix_peer_t *same, *other;
    pmix_buffer_t *msg;
    pmix_status_t rc;
    char detail[320];

    rc = PMIx_Register_event_handler(codes, 2, NULL, 0, count_events, NULL, NULL);
    if (0 > rc) {
        report("register the event handler", 0, PMIx_Error_string(rc));
        return;
    }

    /* a server speaking what the primary does */
    same = server_peer(OTHER_NSPACE "-same", me->compat.bfrops, me->compat.type);
    msg = event_msg(same, CODE_SAME, "same", PMIX_RANGE_LOCAL);
    if (NULL == msg) {
        report("an event from a server of the primary's format", 0, "could not pack it");
    } else {
        deliver(same, PMIX_PTL_TAG_NOTIFY, msg);
        snprintf(detail, sizeof(detail), "handler ran %d times, info \"%s\"",
                 wait_for(&got_same), seen_same);
        report("an event from a server of the primary's format",
               1 == got_same && 0 == strcmp(seen_same, "same"), detail);
    }
    PMIX_RELEASE(same);

    /* a server speaking another: the other buffer type, and an earlier
     * bfrops module where one is built */
#if PMIX_ENABLE_LEGACY_SUPPORT
    other_bfrops = pmix_bfrops_base_assign_module("v41");
#endif
    if (NULL == other_bfrops) {
        other_bfrops = me->compat.bfrops;
    }
    other_type = (PMIX_BFROP_BUFFER_FULLY_DESC == me->compat.type) ? PMIX_BFROP_BUFFER_NON_DESC
                                                                   : PMIX_BFROP_BUFFER_FULLY_DESC;
    other = server_peer(OTHER_NSPACE, other_bfrops, other_type);
    msg = event_msg(other, CODE_OTHER, "other", PMIX_RANGE_LOCAL);
    if (NULL == msg) {
        report("an event from a server of another format", 0, "could not pack it");
    } else {
        deliver(other, PMIX_PTL_TAG_NOTIFY, msg);
        snprintf(detail, sizeof(detail), "handler ran %d times, info \"%s\" (%s)",
                 wait_for(&got_other), seen_other, other_bfrops->version);
        report("an event from a server of another format",
               1 == got_other && 0 == strcmp(seen_other, "other"), detail);
    }
    PMIX_RELEASE(other);
}

static volatile int got_large = 0;

static void count_large(size_t id, pmix_status_t status, const pmix_proc_t *source,
                        pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                        pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(id, status, source, info, ninfo, results, nresults);
    ++got_large;
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

static void check_large_event(void)
{
    pmix_status_t code = PMIX_EXTERNAL_ERR_BASE - 77, rc, hdlr;
    pmix_byte_object_t bo;
    pmix_info_t info;

    hdlr = PMIx_Register_event_handler(&code, 1, NULL, 0, count_large, NULL, NULL);
    bo.size = 17 * 1024 * 1024;
    bo.bytes = (char *) calloc(1, bo.size);
    PMIX_INFO_LOAD(&info, "tool-servers.large", &bo, PMIX_BYTE_OBJECT);
    free(bo.bytes);
    rc = PMIx_Notify_event(code, NULL, PMIX_RANGE_PROC_LOCAL, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    report("a tool's event for itself that is too large to keep is delivered",
           0 <= hdlr && (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) &&
               wait_for(&got_large), PMIx_Error_string(rc));
    if (0 <= hdlr) {
        PMIx_Deregister_event_handler((size_t) hdlr, NULL, NULL);
    }
}

static void check_attach(int urifd)
{
    pmix_proc_t myproc, server;
    pmix_info_t info;
    pmix_status_t rc;
    char uri[2048];
    char detail[320];
    ssize_t n;

    n = read(urifd, uri, sizeof(uri) - 1);
    if (0 >= n) {
        report("read the server's URI", 0, "nothing arrived");
        return;
    }
    uri[n] = '\0';

    PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
    rc = PMIx_tool_attach_to_server(&myproc, &server, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if (PMIX_SUCCESS != rc) {
        report("attach to a server that is not our primary", 0, PMIx_Error_string(rc));
        return;
    }
    snprintf(detail, sizeof(detail), "attached to %s:%u", server.nspace, server.rank);
    report("attach to a server that is not our primary",
           0 == strcmp(server.nspace, SERVER_NSPACE), detail);

    report("not connected after attaching to a server that is not our primary",
           !PMIx_tool_is_connected(), "PMIx_tool_is_connected answered true");

    rc = PMIx_tool_set_server(&server, NULL, 0);
    report("make the attached server our primary", PMIX_SUCCESS == rc, PMIx_Error_string(rc));
    report("connected once the attached server is our primary", PMIx_tool_is_connected(),
           "PMIx_tool_is_connected answered false");
}

/* put a peer in the list of those connected to us, or take it out */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *peer;
} listing_t;
static PMIX_CLASS_INSTANCE(listing_t, pmix_object_t, NULL, NULL);

static void list_cb(int sd, short args, void *cbdata)
{
    listing_t *l = (listing_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(l);
    if (0 > l->peer->index) {
        l->peer->index = pmix_pointer_array_add(&pmix_server_globals.clients, l->peer);
    } else {
        pmix_pointer_array_set_item(&pmix_server_globals.clients, l->peer->index, NULL);
        l->peer->index = -1;
    }
    PMIX_WAKEUP_THREAD(&l->lock);
}

static void toggle_listed(pmix_peer_t *peer)
{
    listing_t *l = PMIX_NEW(listing_t);

    PMIX_CONSTRUCT_LOCK(&l->lock);
    l->peer = peer;
    PMIX_THREADSHIFT(l, list_cb);
    PMIX_WAIT_THREAD(&l->lock);
    PMIX_DESTRUCT_LOCK(&l->lock);
    PMIX_RELEASE(l);
}

/* make a process that connected to us, as the given user, our server; then
 * go back to the one we had */
static pmix_status_t switch_to(const char *nspace, uid_t uid, const char *named, bool *unchanged)
{
    pmix_info_t info;
    pmix_peer_t *was = pmix_client_globals.myserver, *p;
    pmix_proc_t old, new;
    pmix_status_t rc;

    p = server_peer(nspace, was->nptr->compat.bfrops, was->nptr->compat.type);
    p->upstream = false;
    p->index = -1;
    p->info->uid = uid;
    p->info->gid = (gid_t) -1;
    toggle_listed(p);
    PMIX_LOAD_PROCID(&old, was->info->pname.nspace, was->info->pname.rank);
    PMIX_LOAD_PROCID(&new, nspace, 0);
    if (NULL == named) {
        rc = PMIx_tool_set_server(&new, NULL, 0);
    } else {
        PMIX_INFO_LOAD(&info, PMIX_SERVER_UID, named, PMIX_STRING);
        rc = PMIx_tool_set_server(&new, &info, 1);
        PMIX_INFO_DESTRUCT(&info);
    }
    *unchanged = (was == pmix_client_globals.myserver);
    if (PMIX_SUCCESS == rc) {
        (void) PMIx_tool_set_server(&old, NULL, 0);
    }
    toggle_listed(p);
    PMIX_RELEASE(p);
    return rc;
}

static void check_switch(void)
{
    uid_t other = geteuid() + 1, *uids = pmix_ptl_base.access_uids;
    size_t nuids = pmix_ptl_base.naccess_uids;
    pmix_proc_t server;
    pmix_info_t info;
    pmix_status_t rc;
    bool unchanged;
    char both[64], one[32];

    rc = switch_to(OTHER_NSPACE "-stranger", other, NULL, &unchanged);
    report("another user's process that connected to us is not made our server",
           PMIX_ERR_INVALID_CRED == rc && unchanged, PMIx_Error_string(rc));
    rc = switch_to(OTHER_NSPACE "-mine", geteuid(), NULL, &unchanged);
    report("one of our own user's is", PMIX_SUCCESS == rc && !unchanged,
           PMIx_Error_string(rc));
    pmix_ptl_base.access_uids = &other;
    pmix_ptl_base.naccess_uids = 1;
    rc = switch_to(OTHER_NSPACE "-named", other, NULL, &unchanged);
    report("and one of a user ptl_base_server_access names",
           PMIX_SUCCESS == rc && !unchanged, PMIx_Error_string(rc));
    pmix_ptl_base.access_uids = uids;
    pmix_ptl_base.naccess_uids = nuids;

    /* the users named in the call are the only ones taken */
    snprintf(one, sizeof(one), "%lu", (unsigned long) other);
    snprintf(both, sizeof(both), "%lu,%s", (unsigned long) geteuid(), one);
    rc = switch_to(OTHER_NSPACE "-listed", other, both, &unchanged);
    report("one of a user the call names is made our server", PMIX_SUCCESS == rc && !unchanged,
           PMIx_Error_string(rc));
    rc = switch_to(OTHER_NSPACE "-unlisted", geteuid(), one, &unchanged);
    report("and one of our own user's is not, where the call names another",
           PMIX_ERR_INVALID_CRED == rc && unchanged, PMIx_Error_string(rc));
    rc = switch_to(OTHER_NSPACE "-bad", geteuid(), "root", &unchanged);
    report("a list that names no uid is refused", PMIX_ERR_BAD_PARAM == rc && unchanged,
           PMIx_Error_string(rc));
    /* our present server is one we connected to */
    PMIX_LOAD_PROCID(&server, pmix_client_globals.myserver->info->pname.nspace,
                     pmix_client_globals.myserver->info->pname.rank);
    PMIX_INFO_LOAD(&info, PMIX_SERVER_UID, one, PMIX_STRING);
    rc = PMIx_tool_set_server(&server, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    report("the users named apply to a server we connected to",
           PMIX_ERR_INVALID_CRED == rc && PMIx_tool_is_connected(), PMIx_Error_string(rc));
}

/* an event from a server that is not our primary, then one of our own:
 * the primary is to get the second alone - it says which it got */
static void check_not_passed_on(void)
{
    pmix_namespace_t *me = pmix_client_globals.myserver->nptr;
    pmix_status_t code = CODE_PASSED, rc;
    pmix_peer_t *other;
    pmix_buffer_t *msg;

    rc = PMIx_Register_event_handler(&code, 1, NULL, 0, count_events, NULL, NULL);
    if (0 > rc) {
        report("register for the other server's event", 0, PMIx_Error_string(rc));
        return;
    }
    other = server_peer(OTHER_NSPACE "-session", me->compat.bfrops, me->compat.type);
    msg = event_msg(other, CODE_PASSED, "session", PMIX_RANGE_SESSION);
    if (NULL == msg) {
        report("an event of session range from another server", 0, "could not pack it");
    } else {
        deliver(other, PMIX_PTL_TAG_NOTIFY, msg);
        report("an event of session range from another server runs our handler",
               1 == wait_for(&got_passed), "the handler did not run once");
    }
    PMIX_RELEASE(other);
    rc = PMIx_Notify_event(CODE_OWN, NULL, PMIX_RANGE_SESSION, NULL, 0, NULL, NULL);
    report("raise an event of our own", PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc,
           PMIx_Error_string(rc));
}

/* a tool given its server's URI, handing back what its init returned */
static int run_init_only(int urifd, int resultfd)
{
    pmix_proc_t myproc;
    pmix_info_t info;
    pmix_status_t rc;
    char uri[2048];
    ssize_t n;

    n = read(urifd, uri, sizeof(uri) - 1);
    if (0 >= n) {
        return 1;
    }
    uri[n] = '\0';
    alarm(60);
    PMIX_INFO_LOAD(&info, PMIX_SERVER_URI, uri, PMIX_STRING);
    rc = PMIx_tool_init(&myproc, &info, 1);
    PMIX_INFO_DESTRUCT(&info);
    if ((ssize_t) sizeof(rc) != write(resultfd, &rc, sizeof(rc))) {
        return 1;
    }
    if (PMIX_SUCCESS == rc) {
        PMIx_tool_finalize();
    }
    return 0;
}

static int run_tool(int urifd)
{
    pmix_proc_t myproc;
    pmix_info_t tinfo;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != rc) {
        report("tool init", 0, PMIx_Error_string(rc));
        return nfail;
    }

    check_event_formats();
    check_large_event();
    check_attach(urifd);
    if (PMIx_tool_is_connected()) {
        check_switch();
        check_not_passed_on();
    }

    rc = PMIx_tool_finalize();
    if (PMIX_SUCCESS != rc) {
        report("tool finalize", 0, PMIx_Error_string(rc));
    }
    return nfail;
}

/* ---------- the server ---------- */

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    PMIX_LOAD_PROCID(&proc, "tool-servers-tool", 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static volatile int host_passed = 0;
static volatile int host_own = 0;

static pmix_status_t notify_event_fn(pmix_status_t code, const pmix_proc_t *source,
                                     pmix_data_range_t range, pmix_info_t info[], size_t ninfo,
                                     pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(source, range, info, ninfo, cbfunc, cbdata);

    if (CODE_PASSED == code) {
        ++host_passed;
    } else if (CODE_OWN == code) {
        ++host_own;
    }
    return PMIX_OPERATION_SUCCEEDED;
}

static pmix_server_module_t mymodule = {
    .tool_connected = tool_connected_fn,
    .notify_event = notify_event_fn
};

/* ---------- job data that names another namespace ---------- */

static pmix_gds_base_module_register_job_info_fn_t real_job_info;

/* the job data the datastore gives, under another namespace's name */
static pmix_status_t other_job_info(struct pmix_peer_t *pr, pmix_buffer_t *reply)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_buffer_t data;
    char *nspace = NULL, *other = OTHER_NSPACE;
    int32_t cnt = 1;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&data, pmix_buffer_t);
    rc = real_job_info(pr, &data);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_UNPACK(rc, peer, &data, &nspace, &cnt, PMIX_STRING);
        free(nspace);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, peer, reply, &other, 1, PMIX_STRING);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_COPY_PAYLOAD(rc, peer, reply, &data);
    }
    PMIX_DESTRUCT(&data);
    return rc;
}

typedef struct {
    pid_t pid;
    int urifd;    // we write its server's URI here
    int resultfd; // and read what its init returned here
} init_kid_t;

static bool start_init_kid(init_kid_t *k)
{
    int up[2], rp[2];

    if (0 != pipe(up) || 0 != pipe(rp)) {
        return false;
    }
    k->pid = fork();
    if (0 == k->pid) {
        close(up[1]);
        close(rp[0]);
        _exit(run_init_only(up[0], rp[1]));
    }
    close(up[0]);
    close(rp[1]);
    k->urifd = up[1];
    k->resultfd = rp[0];
    return 0 < k->pid;
}

static bool send_uri(init_kid_t *k, const char *uri)
{
    bool ok = ((ssize_t) strlen(uri) == write(k->urifd, uri, strlen(uri)));

    close(k->urifd);
    return ok;
}

/* what the tool's init returned, or PMIX_ERROR if it did not say */
static pmix_status_t finish_init_kid(init_kid_t *k)
{
    pmix_status_t rc = PMIX_ERROR;

    if ((ssize_t) sizeof(rc) != read(k->resultfd, &rc, sizeof(rc))) {
        rc = PMIX_ERROR;
    }
    close(k->resultfd);
    waitpid(k->pid, NULL, 0);
    return rc;
}

static void check_job_data(init_kid_t *k, const char *uri)
{
    pmix_gds_base_module_t *hash = pmix_globals.mypeer->nptr->compat.gds;
    pmix_status_t rc;

    real_job_info = hash->register_job_info;
    hash->register_job_info = other_job_info;
    if (!send_uri(k, uri)) {
        report("hand the second tool the server's URI", 0, "a short write");
    }
    rc = finish_init_kid(k);
    hash->register_job_info = real_job_info;
    report("a tool refuses job data for another namespace", PMIX_ERR_INVALID_VAL == rc,
           PMIx_Error_string(rc));
}

/* ---------- the datastores a tool offers ---------- */

static bool read_all(int sd, char *buf, size_t len)
{
    size_t got = 0;
    ssize_t n;

    while (got < len) {
        n = read(sd, buf + got, len - got);
        if (0 >= n) {
            return false;
        }
        got += (size_t) n;
    }
    return true;
}

static void check_offer(init_kid_t *k)
{
    /* the offer ends with its list of datastores: how many, and each name */
    static const char hash_only[] = "\1" "hash";
    /* security\0wire format\0<buffer type>datastore\0 */
    static const char choice[] = "native\0" "v70\0" "\1" "shmem3";
    struct sockaddr_un sa;
    struct pollfd pfd;
    pmix_ptl_hdr_t hdr;
    char uri[256], buf[4096], detail[128];
    pmix_status_t rc;
    uint32_t u32;
    bool have = false, only = false;
    int lsd, sd = -1;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "/tmp/pmix-offer.%lu", (unsigned long) getpid());
    unlink(sa.sun_path);
    lsd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (0 > lsd || 0 != bind(lsd, (struct sockaddr *) &sa, sizeof(sa)) || 0 != listen(lsd, 1)) {
        report("a tool offers the hash datastore alone", 0, "could not make the socket");
        close(k->urifd);
        (void) finish_init_kid(k);
        return;
    }
    snprintf(uri, sizeof(uri), "%s.0;usock://%s", OTHER_NSPACE, sa.sun_path);
    if (!send_uri(k, uri)) {
        report("hand the third tool a URI", 0, "a short write");
    }
    pfd.fd = lsd;
    pfd.events = POLLIN;
    if (1 == poll(&pfd, 1, 20000)) {
        sd = accept(lsd, NULL, NULL);
    }
    if (0 <= sd) {
        have = read_all(sd, (char *) &hdr, sizeof(hdr)) && sizeof(hash_only) < hdr.nbytes &&
               hdr.nbytes <= sizeof(buf) && read_all(sd, buf, hdr.nbytes);
        only = have && 0 == memcmp(buf + hdr.nbytes - sizeof(hash_only), hash_only,
                                   sizeof(hash_only));
        u32 = htonl((uint32_t) PMIX_SUCCESS);
        (void) !write(sd, &u32, sizeof(u32));
        u32 = htonl((uint32_t) sizeof(choice));
        (void) !write(sd, &u32, sizeof(u32));
        (void) !write(sd, choice, sizeof(choice));
        /* a tool that takes the choice sends its credential, and gets no
         * answer to it */
        pfd.fd = sd;
        (void) poll(&pfd, 1, 20000);
        close(sd);
    }
    close(lsd);
    unlink(sa.sun_path);
    rc = finish_init_kid(k);
    report("a tool offers the hash datastore alone", only,
           have ? "its offer does not end with that one name" : "no offer arrived");
    snprintf(detail, sizeof(detail), "init returned %s", PMIx_Error_string(rc));
    report("a tool refuses a datastore it did not offer", PMIX_ERR_NOT_SUPPORTED == rc, detail);
}

int main(int argc, char **argv)
{
    pmix_info_t sinfo[2];
    pmix_status_t rc;
    int uripipe[2];
    pid_t child;
    int status = 0;
    bool flag = true;
    char *uri, detail[128];
    init_kid_t kids[2];
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stdout, "tool_servers:\n");
    signal(SIGPIPE, SIG_IGN);

    /* every tool is forked before any PMIx call */
    if (!start_init_kid(&kids[0]) || !start_init_kid(&kids[1])) {
        fprintf(stdout, "  FAIL: could not start the tools\n");
        return 1;
    }
    if (0 != pipe(uripipe)) {
        fprintf(stdout, "  FAIL: pipe\n");
        return 1;
    }
    child = fork();
    if (0 > child) {
        fprintf(stdout, "  FAIL: fork\n");
        return 1;
    }
    if (0 == child) {
        close(uripipe[1]);
        for (int n = 0; n < 2; n++) {
            close(kids[n].urifd);
            close(kids[n].resultfd);
        }
        _exit(run_tool(uripipe[0]));
    }
    close(uripipe[0]);

    PMIX_INFO_LOAD(&sinfo[0], PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&sinfo[1], PMIX_SERVER_NSPACE, SERVER_NSPACE, PMIX_STRING);
    rc = PMIx_server_init(&mymodule, sinfo, 2);
    PMIX_INFO_DESTRUCT(&sinfo[0]);
    PMIX_INFO_DESTRUCT(&sinfo[1]);
    if (PMIX_SUCCESS != rc) {
        report("server init", 0, PMIx_Error_string(rc));
        close(uripipe[1]);
        waitpid(child, &status, 0);
        for (int n = 0; n < 2; n++) {
            close(kids[n].urifd);
            (void) finish_init_kid(&kids[n]);
        }
        goto done;
    }
    uri = (NULL != pmix_ptl_base.listener.uri) ? pmix_ptl_base.listener.uri
                                               : pmix_ptl_base.local_listener.uri;
    if (NULL == uri || (ssize_t) strlen(uri) != write(uripipe[1], uri, strlen(uri))) {
        report("hand the tool the server's URI", 0, "no URI, or a short write");
    }
    close(uripipe[1]);

    waitpid(child, &status, 0);
    progress_barrier();
    snprintf(detail, sizeof(detail), "the host got it %d times, and the tool's own %d times",
             host_passed, host_own);
    report("an event from another server does not reach our primary",
           0 == host_passed && 1 == host_own, detail);

    if (NULL != uri) {
        check_job_data(&kids[0], uri);
    } else {
        close(kids[0].urifd);
        (void) finish_init_kid(&kids[0]);
    }
    check_offer(&kids[1]);
    PMIx_server_finalize();

done:
    if (!WIFEXITED(status)) {
        report("the tool ran to completion", 0, "it died on a signal");
    } else {
        nfail += WEXITSTATUS(status);
    }
    fprintf(stdout, "tool_servers: %d failed\n", nfail);
    return (0 == nfail) ? 0 : 1;
}
