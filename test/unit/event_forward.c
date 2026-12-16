/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * What a PMIx server decides to forward, and what the receiving client
 * does with an event none of its handlers accepted. Both halves of that
 * were wrong, and both need a real client behind a real socket - which
 * is why this program forks and execs itself rather than driving the
 * library in one process.
 *
 * Case 1 - the server's fan-out filter must not drop an event a local
 * handler wanted. The filter matches on the event code; it deliberately
 * does not consult the affected-proc list a registration carried,
 * because that list belongs to one registration *message* and a peer's
 * handlers do not agree on it. The client here registers a handler
 * restricted to one process and then a second handler with no
 * restriction at all - the second sends no message, since the code is
 * already active and it carries no directives - and the event names a
 * third process. Only the unrestricted handler may fire.
 *
 * Case 2 - an event that arrived and matched nothing must be parked, so
 * a handler registering a moment later still gets it. The client
 * registers a handler whose *source range* excludes the server, which
 * the server cannot know (a handler's range never leaves its own
 * process), so the event is forwarded, rejected locally, and has
 * nowhere to go but the cache. A second handler then registers and must
 * be given it.
 *
 * The ordering in case 2 is what makes it an assertion rather than a
 * race: the client makes a blocking round trip to the server before
 * registering the second handler, and the notification travels the same
 * socket ahead of that reply, so the event has been received and
 * rejected by the time the second handler exists. Without that, a
 * library that never parks anything would still pass by delivering the
 * event live.
 *
 * Case 3 - a client takes an event (PMIX_PTL_TAG_NOTIFY) only from the
 * server it connected to. The client puts one event through its own
 * receive path as though a peer it did not connect to had sent it - a
 * peer that is its server in every respect but that one - and another
 * from its server, and only the second may reach its handler.
 *
 * Case 4 - a registration the server rejects does not replay cached
 * events, and leaves nothing behind. The client registers a
 * process-local handler for a system event code and raises a
 * process-local event with that code, which the handler receives and the
 * client caches. It then registers a second handler for the code; that
 * registration goes to the server, whose host register_events rejects
 * it. The rejection must be reported, the cached event must not be
 * delivered again, and the client's count of registrations for the code
 * must be back where it was - so that a third registration for the code
 * is sent to the server again. The server counts the host up-calls it
 * makes for the code and expects one per registration sent.
 *
 * Case 5 - a one-shot handler that fires leaves nothing behind on the
 * server. When it is the only handler for its code, firing removes the
 * code from the client, so the next registration for the code is sent
 * to the server again. The server must have been told to drop the old
 * one, or each cycle leaves it holding one more record for the client -
 * and those count against pmix_server_max_event_regs_per_peer, which the
 * server here sets low. The client registers and fires a one-shot
 * handler for one code many more times than that limit allows, and
 * every registration must be accepted.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* codes with no meaning to the library, so nothing else reacts to them */
#define CODE_DROP  (PMIX_EXTERNAL_ERR_BASE - 51)
#define CODE_PARK  (PMIX_EXTERNAL_ERR_BASE - 52)
/* case 3: from a peer the client did not connect to, and from its server */
#define CODE_DOWNSTREAM (PMIX_EXTERNAL_ERR_BASE - 53)
#define CODE_UPSTREAM   (PMIX_EXTERNAL_ERR_BASE - 54)
/* case 4: a system event code no part of the library acts on */
#define CODE_REJECT     (PMIX_EVENT_SYS_BASE - 50)
/* case 5: the code of the one-shot handler, the server's limit on the
 * client's registrations, and how many times the handler is registered */
#define CODE_ONESHOT    (PMIX_EXTERNAL_ERR_BASE - 55)
#define REG_LIMIT       16
#define ONESHOT_CYCLES  (2 * REG_LIMIT)

#define NSPACE     "event-fwd"
/* processes that are neither the client nor each other */
#define NS_ASKED   "event-fwd-asked-about"
#define NS_HAPPENED "event-fwd-happened-to"

/* how long to wait for a handler that must fire, and for one that must not */
#define LOUD_SECS  20
#define QUIET_SECS 2

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed, const char *detail)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s (%s)\n", name, NULL == detail ? "" : detail);
        ++nfail;
    }
}

/* ------------------------------------------------------------------ */
/* the client                                                         */
/* ------------------------------------------------------------------ */

static volatile int fired_restricted = 0;
static volatile int fired_open = 0;
static volatile int fired_ranged = 0;
static volatile int fired_late = 0;

static void count_hdlr(volatile int *counter, pmix_event_notification_cbfunc_fn_t cbfunc,
                       void *cbdata)
{
    ++(*counter);
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

static void hdlr_restricted(size_t id, pmix_status_t status, const pmix_proc_t *source,
                            pmix_info_t info[], size_t ninfo, pmix_info_t results[],
                            size_t nresults, pmix_event_notification_cbfunc_fn_t cbfunc,
                            void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_restricted, cbfunc, cbdata);
}

static void hdlr_open(size_t id, pmix_status_t status, const pmix_proc_t *source,
                      pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_open, cbfunc, cbdata);
}

static void hdlr_ranged(size_t id, pmix_status_t status, const pmix_proc_t *source,
                        pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                        pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_ranged, cbfunc, cbdata);
}

static void hdlr_late(size_t id, pmix_status_t status, const pmix_proc_t *source,
                      pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_late, cbfunc, cbdata);
}

static volatile int fired_down = 0;
static volatile int fired_up = 0;
static volatile int fired_local = 0;
static volatile int fired_rejected = 0;

static void hdlr_local(size_t id, pmix_status_t status, const pmix_proc_t *source,
                       pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                       pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_local, cbfunc, cbdata);
}

static volatile int fired_oneshot = 0;

static void hdlr_oneshot(size_t id, pmix_status_t status, const pmix_proc_t *source,
                         pmix_info_t info[], size_t ninfo, pmix_info_t results[],
                         size_t nresults, pmix_event_notification_cbfunc_fn_t cbfunc,
                         void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_oneshot, cbfunc, cbdata);
}

static void hdlr_rejected(size_t id, pmix_status_t status, const pmix_proc_t *source,
                          pmix_info_t info[], size_t ninfo, pmix_info_t results[],
                          size_t nresults, pmix_event_notification_cbfunc_fn_t cbfunc,
                          void *cbdata)
{
    (void) id; (void) status; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr(&fired_rejected, cbfunc, cbdata);
}

static void hdlr_sender(size_t id, pmix_status_t status, const pmix_proc_t *source,
                        pmix_info_t info[], size_t ninfo, pmix_info_t results[], size_t nresults,
                        pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) id; (void) source; (void) info; (void) ninfo;
    (void) results; (void) nresults;
    count_hdlr((CODE_DOWNSTREAM == status) ? &fired_down : &fired_up, cbfunc, cbdata);
}

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
} barrier_t;
static PMIX_CLASS_INSTANCE(barrier_t, pmix_object_t, NULL, NULL);

static void barrier_cb(int sd, short args, void *cbdata)
{
    barrier_t *b = (barrier_t *) cbdata;
    (void) sd; (void) args;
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

/* hand an event to our receive path as a message "peer" sent - where a
 * message read off that peer's socket goes */
static bool deliver_event(pmix_peer_t *peer, pmix_status_t code)
{
    pmix_peer_t *server = pmix_client_globals.myserver;
    pmix_buffer_t *payload;
    pmix_ptl_recv_t *msg;
    pmix_cmd_t cmd = PMIX_NOTIFY_CMD;
    pmix_proc_t source;
    pmix_data_range_t range = PMIX_RANGE_LOCAL;
    size_t ninfo = 0, nbytes = 0;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&source, NSPACE, PMIX_RANK_WILDCARD);
    payload = PMIX_NEW(pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, server, payload, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, payload, &code, 1, PMIX_STATUS);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, payload, &source, 1, PMIX_PROC);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, payload, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, server, payload, &range, 1, PMIX_DATA_RANGE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(payload);
        return false;
    }
    msg = PMIX_NEW(pmix_ptl_recv_t);
    PMIX_RETAIN(peer);
    msg->peer = peer;
    msg->hdr.tag = PMIX_PTL_TAG_NOTIFY;
    PMIX_UNLOAD_BUFFER(payload, msg->data, nbytes);
    msg->hdr.nbytes = (uint32_t) nbytes;
    PMIX_RELEASE(payload);
    PMIX_THREADSHIFT(msg, pmix_ptl_base_process_msg);
    progress_barrier();
    return true;
}

static void reg_cbfunc(pmix_status_t status, size_t refid, void *cbdata)
{
    pmix_status_t *sp = (pmix_status_t *) cbdata;
    (void) refid;
    *sp = status;
}

/* how many registrations this client holds for a code with its server */
static size_t actives_for(pmix_status_t code)
{
    pmix_active_code_t *active;
    size_t n = 0;

    PMIX_LIST_FOREACH (active, &pmix_globals.events.actives, pmix_active_code_t) {
        if (active->code == code) {
            n += active->nregs;
        }
    }
    return n;
}

/* register one handler and block until the registration is acknowledged.
 * The info array must stay alive across the wait - the library does not
 * copy it - which is why it is the caller's and not built in here. */
static pmix_status_t register_hdlr(pmix_status_t code, pmix_info_t *info, size_t ninfo,
                                   pmix_notification_fn_t fn)
{
    pmix_status_t regstatus = PMIX_ERR_WOULD_BLOCK;
    int i;

    PMIx_Register_event_handler(&code, 1, info, ninfo, fn, reg_cbfunc, (void *) &regstatus);
    for (i = 0; i < 400 && PMIX_ERR_WOULD_BLOCK == regstatus; i++) {
        usleep(50000);
    }
    return regstatus;
}

static int wait_fires(volatile int *counter, int secs)
{
    int i;

    for (i = 0; i < secs * 10; i++) {
        if (0 < *counter) {
            break;
        }
        usleep(100000);
    }
    return *counter;
}

/* A blocking round trip to the server, used only for its ordering: the
 * notification the server sent before this went out travels the same
 * socket, so it has been received and processed by the time we return.
 *
 * A query rather than a get: a get for a key nobody has posted parks
 * until the key appears, which would simply hang. This server has no
 * host query interface, so the request comes back as soon as the server
 * has looked at it. */
static void round_trip(void)
{
    pmix_query_t *query;
    pmix_info_t *results = NULL;
    size_t nresults = 0;
    pmix_status_t rc;

    PMIX_QUERY_CREATE(query, 1);
    PMIX_ARGV_APPEND(rc, query[0].keys, PMIX_QUERY_NAMESPACES);
    if (PMIX_SUCCESS != rc) {
        PMIX_QUERY_FREE(query, 1);
        return;
    }
    (void) PMIx_Query_info(query, 1, &results, &nresults);
    PMIX_QUERY_FREE(query, 1);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
}

static int sync_with_server(int readyfd, int gofd)
{
    char c = 'r';

    if (1 != write(readyfd, &c, 1)) {
        return 0;
    }
    if (1 != read(gofd, &c, 1)) {
        return 0;
    }
    return 1;
}

static int run_client(int readyfd, int gofd)
{
    pmix_proc_t myproc, asked, rngproc;
    pmix_info_t info[2];
    pmix_status_t rc;
    pmix_data_range_t range = PMIX_RANGE_CUSTOM;
    size_t nactive;
    int fires;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  client: PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* ---- case 1: an affected-restricted registration must not speak
     * for the handlers registered after it ---- */
    PMIX_LOAD_PROCID(&asked, NS_ASKED, 0);
    PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, &asked, PMIX_PROC);
    rc = register_hdlr(CODE_DROP, info, 1, hdlr_restricted);
    PMIX_INFO_DESTRUCT(&info[0]);
    if (0 > rc) {
        fprintf(stderr, "  client: restricted registration failed: %s\n", PMIx_Error_string(rc));
        goto done;
    }
    /* no directives and the code is already active, so this registration
     * is never sent to the server - the server's record of what we want
     * still says only what the handler above asked for */
    rc = register_hdlr(CODE_DROP, NULL, 0, hdlr_open);
    if (0 > rc) {
        fprintf(stderr, "  client: unrestricted registration failed: %s\n",
                PMIx_Error_string(rc));
        goto done;
    }

    if (!sync_with_server(readyfd, gofd)) {
        goto done;
    }

    fires = wait_fires(&fired_open, LOUD_SECS);
    report("an unrestricted handler receives an event the server was told "
           "another handler did not want",
           1 == fires, "the server dropped it");
    report("the restricted handler is not given an event about a process it "
           "did not ask about",
           0 == fired_restricted, "it fired");

    /* ---- case 2: an event nothing accepted is parked for a handler
     * that registers later ---- */
    PMIX_LOAD_PROCID(&rngproc, NS_ASKED, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_CUSTOM_RANGE, &rngproc, PMIX_PROC);
    rc = register_hdlr(CODE_PARK, info, 2, hdlr_ranged);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    if (0 > rc) {
        fprintf(stderr, "  client: range-restricted registration failed: %s\n",
                PMIx_Error_string(rc));
        goto done;
    }

    if (!sync_with_server(readyfd, gofd)) {
        goto done;
    }

    /* order ourselves behind the notification the server has now sent */
    round_trip();

    fires = wait_fires(&fired_ranged, QUIET_SECS);
    report("a handler is not given an event from a source outside the range "
           "it registered with",
           0 == fires, "it fired");

    /* registering this one replays anything parked that it matches. It
     * carries no directives and CODE_PARK is already active, so nothing
     * about this registration reaches the server: whatever it sees came
     * out of our own cache */
    rc = register_hdlr(CODE_PARK, NULL, 0, hdlr_late);
    if (0 > rc) {
        fprintf(stderr, "  client: late registration failed: %s\n", PMIx_Error_string(rc));
        goto done;
    }
    fires = wait_fires(&fired_late, LOUD_SECS);
    report("an event no handler accepted is parked and replayed to a handler "
           "that registers afterwards",
           1 == fires, "it was dropped");

    /* ---- case 3: an event only from the server we connected to ---- */
    {
        pmix_status_t sendercodes[2] = {CODE_DOWNSTREAM, CODE_UPSTREAM};
        pmix_peer_t *server = pmix_client_globals.myserver;
        pmix_peer_t *other;
        pmix_status_t regstatus = PMIX_ERR_WOULD_BLOCK;
        int i;

        if (NULL == server || !server->upstream) {
            report("the client's server is a peer it connected to", 0, "it is not");
            goto done;
        }
        PMIx_Register_event_handler(sendercodes, 2, NULL, 0, hdlr_sender, reg_cbfunc,
                                    (void *) &regstatus);
        for (i = 0; i < 400 && PMIX_ERR_WOULD_BLOCK == regstatus; i++) {
            usleep(50000);
        }
        if (0 > regstatus) {
            fprintf(stderr, "  client: sender registration failed: %s\n",
                    PMIx_Error_string(regstatus));
            goto done;
        }
        /* our server in every respect but one: we did not open the
         * connection to it */
        other = PMIX_NEW(pmix_peer_t);
        PMIX_RETAIN(server->nptr);
        other->nptr = server->nptr;
        PMIX_RETAIN(server->info);
        other->info = server->info;
        memcpy(&other->proc_type, &server->proc_type, sizeof(pmix_proc_type_t));
        other->upstream = false;

        /* the server's is delivered after the other's, on the same
         * thread, so once it has fired the other has had its chance */
        if (!deliver_event(other, CODE_DOWNSTREAM) || !deliver_event(server, CODE_UPSTREAM)) {
            fprintf(stderr, "  client: could not pack the events\n");
            PMIX_RELEASE(other);
            goto done;
        }
        fires = wait_fires(&fired_up, LOUD_SECS);
        progress_barrier();
        report("a client acts on an event from its server", 1 == fires,
               "its handler did not fire");
        report("a client ignores an event from a peer it did not connect to",
               0 == fired_down, "its handler fired");
        PMIX_RELEASE(other);
    }

    /* ---- case 4: a rejected registration replays nothing ---- */
    {
        pmix_data_range_t plocal = PMIX_RANGE_PROC_LOCAL;

        PMIX_INFO_LOAD(&info[0], PMIX_RANGE, &plocal, PMIX_DATA_RANGE);
        rc = register_hdlr(CODE_REJECT, info, 1, hdlr_local);
        PMIX_INFO_DESTRUCT(&info[0]);
        if (0 > rc) {
            fprintf(stderr, "  client: process-local registration failed: %s\n",
                    PMIx_Error_string(rc));
            goto done;
        }
        rc = PMIx_Notify_event(CODE_REJECT, &myproc, PMIX_RANGE_PROC_LOCAL, NULL, 0,
                               NULL, NULL);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "  client: process-local notify failed: %s\n",
                    PMIx_Error_string(rc));
            goto done;
        }
        fires = wait_fires(&fired_local, LOUD_SECS);
        report("a process-local handler receives a process-local event", 1 == fires,
               "it did not fire");

        progress_barrier();
        nactive = actives_for(CODE_REJECT);
        rc = register_hdlr(CODE_REJECT, NULL, 0, hdlr_rejected);
        report("the server's rejection of a registration is reported",
               0 > rc && PMIX_ERR_WOULD_BLOCK != rc, PMIx_Error_string(rc));
        progress_barrier();
        usleep(QUIET_SECS * 1000000);
        progress_barrier();
        report("a rejected registration does not replay the cached event",
               1 == fired_local && 0 == fired_rejected, "the cached event was delivered again");
        report("a rejected registration leaves the code's registration count where it was",
               nactive == actives_for(CODE_REJECT), "the count was not given back");

        /* the code is not registered with the server, so this one has to
         * be sent - and the server rejects it again */
        rc = register_hdlr(CODE_REJECT, NULL, 0, hdlr_rejected);
        report("a later registration for the code is sent to the server again",
               0 > rc && PMIX_ERR_WOULD_BLOCK != rc,
               "it was accepted locally without asking the server");
        if (0 <= rc) {
            PMIx_Deregister_event_handler((size_t) rc, NULL, NULL);
        }
        progress_barrier();
        report("the second rejection leaves the count where it was too",
               nactive == actives_for(CODE_REJECT), "the count was not given back");
    }

    /* ---- case 5: a fired one-shot handler is dropped by the server too ---- */
    {
        int cycle, i, accepted = 0, fired_each = 1;

        PMIX_INFO_LOAD(&info[0], PMIX_EVENT_ONESHOT, NULL, PMIX_BOOL);
        for (cycle = 0; cycle < ONESHOT_CYCLES; cycle++) {
            rc = register_hdlr(CODE_ONESHOT, info, 1, hdlr_oneshot);
            if (PMIX_SUCCESS != rc) {
                fprintf(stderr, "  client: one-shot registration %d refused: %s\n", cycle + 1,
                        PMIx_Error_string(rc));
                break;
            }
            ++accepted;
            rc = PMIx_Notify_event(CODE_ONESHOT, &myproc, PMIX_RANGE_PROC_LOCAL, NULL, 0,
                                   NULL, NULL);
            if (PMIX_SUCCESS != rc) {
                fprintf(stderr, "  client: process-local notify failed: %s\n",
                        PMIx_Error_string(rc));
                break;
            }
            for (i = 0; i < LOUD_SECS * 10 && fired_oneshot <= cycle; i++) {
                usleep(100000);
            }
            if (fired_oneshot != cycle + 1) {
                fired_each = 0;
                break;
            }
            /* the handler is gone, and so is the code's registration */
            progress_barrier();
        }
        PMIX_INFO_DESTRUCT(&info[0]);
        report("a one-shot handler fires once each time it is registered", fired_each,
               "it did not fire, or fired twice");
        report("a one-shot handler can be registered and fired past the server's limit",
               ONESHOT_CYCLES == accepted, "a registration was refused");
    }

done:
    PMIx_Finalize(NULL, 0);
    fprintf(stdout, "  client: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail && 14 == npass) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* the server                                                         */
/* ------------------------------------------------------------------ */

static volatile bool regdone = false;
static volatile int notified = 0;

static void regcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status; (void) cbdata;
    regdone = true;
}

static void opcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status; (void) cbdata;
    ++notified;
}

/* case 4: the host rejects every registration for system events, and
 * counts the ones naming CODE_REJECT */
static volatile int host_reject_calls = 0;

static pmix_status_t host_register_events(pmix_status_t *codes, size_t ncodes,
                                          const pmix_info_t info[], size_t ninfo,
                                          pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;
    (void) info; (void) ninfo; (void) cbfunc; (void) cbdata;

    for (n = 0; n < ncodes; n++) {
        if (CODE_REJECT == codes[n]) {
            ++host_reject_calls;
            break;
        }
    }
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_server_module_t mymodule = {
    .register_events = host_register_events
};

static pmix_status_t register_job(void)
{
    pmix_info_t info[4];
    pmix_proc_t proc;
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 1;
    int i;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &nprocs, PMIX_UINT32);

    /* a pmix_nspace_t rather than the literal: the API takes a
     * fixed-size array, and gcc rejects a shorter literal outright */
    PMIX_LOAD_NSPACE(ns, NSPACE);
    rc = PMIx_server_register_nspace(ns, 1, info, 4, NULL, NULL);
    for (i = 0; i < 4; i++) {
        PMIX_INFO_DESTRUCT(&info[i]);
    }
    free(noderegex);
    free(ppnregex);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    PMIX_LOAD_PROCID(&proc, NSPACE, 0);
    rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, regcbfunc, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    /* don't fork the client until it is registered */
    for (i = 0; i < 400 && !regdone; i++) {
        usleep(50000);
    }
    return PMIX_SUCCESS;
}

/* send one event and do not return until the library is done with it */
static void notify(pmix_status_t code, pmix_info_t *info, size_t ninfo)
{
    int i, was = notified;

    PMIx_Notify_event(code, &pmix_globals.myid, PMIX_RANGE_LOCAL, info, ninfo, opcbfunc, NULL);
    /* PMIx_Notify_event does not copy the directives - the caller keeps
     * them alive until the callback fires */
    for (i = 0; i < 200 && notified == was; i++) {
        usleep(50000);
    }
}

static int wait_readable(int fd, int secs)
{
    fd_set rd;
    struct timeval tv;

    FD_ZERO(&rd);
    FD_SET(fd, &rd);
    tv.tv_sec = secs;
    tv.tv_usec = 0;
    return (0 < select(fd + 1, &rd, NULL, NULL, &tv));
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_info_t sinfo, ainfo;
    pmix_proc_t proc, happened;
    char **client_env = NULL;
    char *client_argv[5];
    char fdbuf[64];
    int readypipe[2], gopipe[2];
    pid_t child;
    int status = 0;
    char c = 'g';
    bool flag = true;

    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    /* re-executed as our own client - the fd numbers ride in argv */
    if (3 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client(atoi(argv[2]), atoi(argv[3]));
    }

    fprintf(stdout, "\n=== event forwarding and caching unit test ===\n\n");

    if (0 != pipe(readypipe) || 0 != pipe(gopipe)) {
        fprintf(stderr, "pipe() failed\n");
        return 1;
    }

    PMIX_INFO_LOAD(&sinfo, PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    rc = PMIx_server_init(&mymodule, &sinfo, 1);
    PMIX_INFO_DESTRUCT(&sinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    /* case 5: few enough registrations that a record left behind by each
     * one-shot cycle runs into the limit well before the cycles end. Set
     * before the client exists, so nothing reads it concurrently */
    pmix_server_globals.max_event_regs_per_peer = REG_LIMIT;

    rc = register_job();
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register the job: %s\n", PMIx_Error_string(rc));
        goto done;
    }

    PMIX_LOAD_PROCID(&proc, NSPACE, 0);
    /* Seed the child's environment with our own before the library adds
     * its variables. Handing execve only the PMIx variables strands the
     * child without the library search path this program was started
     * with - and libtool starts an uninstalled test through a wrapper
     * script that sets exactly that - so the child would silently run
     * against the *installed* PMIx rather than the one under test. */
    client_env = PMIx_Argv_copy(environ);
    rc = PMIx_server_setup_fork(&proc, &client_env);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_setup_fork failed: %s\n", PMIx_Error_string(rc));
        goto done;
    }

    child = fork();
    if (0 > child) {
        fprintf(stderr, "fork() failed\n");
        goto done;
    }
    if (0 == child) {
        /* exec rather than run in the fork: this process has an
         * initialized PMIx server in it, and PMIx_Init would find the
         * one-time-init latch already set */
        close(readypipe[0]);
        close(gopipe[1]);
        client_argv[0] = argv[0];
        client_argv[1] = (char *) "client";
        snprintf(fdbuf, sizeof(fdbuf), "%d", readypipe[1]);
        client_argv[2] = strdup(fdbuf);
        snprintf(fdbuf, sizeof(fdbuf), "%d", gopipe[0]);
        client_argv[3] = strdup(fdbuf);
        client_argv[4] = NULL;
        execve(argv[0], client_argv, client_env);
        fprintf(stderr, "exec of %s failed\n", argv[0]);
        _exit(127);
    }
    close(readypipe[1]);
    close(gopipe[0]);

    /* case 1: the event names a process neither handler asked about */
    if (!wait_readable(readypipe[0], 60) || 1 != read(readypipe[0], &c, 1)) {
        fprintf(stderr, "the client never reported ready\n");
        goto reap;
    }
    PMIX_LOAD_PROCID(&happened, NS_HAPPENED, 0);
    PMIX_INFO_LOAD(&ainfo, PMIX_EVENT_AFFECTED_PROC, &happened, PMIX_PROC);
    notify(CODE_DROP, &ainfo, 1);
    PMIX_INFO_DESTRUCT(&ainfo);
    c = 'g';
    if (1 != write(gopipe[1], &c, 1)) {
        goto reap;
    }

    /* case 2: an event carrying nothing, from us - a source the client's
     * only handler for this code has excluded */
    if (!wait_readable(readypipe[0], 60) || 1 != read(readypipe[0], &c, 1)) {
        fprintf(stderr, "the client never reported ready a second time\n");
        goto reap;
    }
    notify(CODE_PARK, NULL, 0);
    c = 'g';
    if (1 != write(gopipe[1], &c, 1)) {
        goto reap;
    }

reap:
    waitpid(child, &status, 0);
    if (WIFEXITED(status)) {
        status = WEXITSTATUS(status);
    } else {
        fprintf(stderr, "the client died on a signal\n");
        status = 1;
    }
    /* case 4: the client sent two registrations for CODE_REJECT */
    report("the server was asked about each registration the client sent for the code",
           2 == host_reject_calls, "a registration did not reach the server");
    if (0 != nfail) {
        status = 1;
    }

done:
    PMIx_server_finalize();
    if (NULL != client_env) {
        PMIx_Argv_free(client_env);
    }
    if (0 != status) {
        fprintf(stdout, "\n=== FAILED ===\n\n");
        return 1;
    }
    fprintf(stdout, "\n=== PASSED ===\n\n");
    return 0;
}
