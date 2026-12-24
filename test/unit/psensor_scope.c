/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * What a liveness monitor may watch, and how many a process may hold.
 *
 * A file monitor stats its file with the server's privilege, so only a
 * file the requester owns is watched; any other is treated exactly as a
 * file that is not there - the monitor starts, and never alerts. Each
 * process may hold at most psensor_base_max_monitors_per_peer monitors
 * across the heartbeat and file components.
 *
 * The monitors run on a progress thread of their own, started by the
 * first of them, so a stat() that blocks does not stall the server.
 *
 * An alert says which monitor tripped and why: the monitor's ID if the
 * request named one, its settings, and how many checks it missed.
 *
 * An alert is the requester's: it carries the requester's user, so it
 * reaches only whom an event of the requester's would. With no PMIX_RANGE
 * it goes to the requester alone - not even to this server's own
 * handlers.
 *
 * A process's monitors end when it leaves, whether it is a client or a
 * tool. The last reference on it can be a monitor's, and it is destructed
 * on the library's progress thread all the same.
 *
 * This runs a real server with a stub host module and calls psensor on
 * the progress thread, where the server calls it. The alerts are raised
 * with PMIX_RANGE_LOCAL, so this process's own handlers see them; its
 * requesters are peers with no connection, which are sent nothing.
 */

#include "src/include/pmix_config.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/psensor/base/base.h"
#include "src/mca/psensor/psensor.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NS_MINE "pss-mine"

/* the codes the two file monitors raise, so an alert says which fired */
#define CODE_OWNED   (PMIX_EXTERNAL_ERR_BASE - 11)
#define CODE_UNOWNED (PMIX_EXTERNAL_ERR_BASE - 12)
/* and the codes of the monitors whose alerts are read back */
#define CODE_HB      (PMIX_EXTERNAL_ERR_BASE - 13)
#define CODE_HB_NOID (PMIX_EXTERNAL_ERR_BASE - 14)
#define CODE_FILE    (PMIX_EXTERNAL_ERR_BASE - 15)
/* and those of the monitors that say whose alert it is */
#define CODE_WHO     (PMIX_EXTERNAL_ERR_BASE - 16)
#define CODE_NORANGE (PMIX_EXTERNAL_ERR_BASE - 17)
#define CODE_PLOCAL  (PMIX_EXTERNAL_ERR_BASE - 18)

static int npass = 0;
static int nfail = 0;
static volatile int owned_alerts = 0;
static volatile int unowned_alerts = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

/* ------------------------------------------------------------------ */
/* running a call on the progress thread                               */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    void (*fn)(void *);
    void *arg;
} shift_t;
static PMIX_CLASS_INSTANCE(shift_t, pmix_object_t, NULL, NULL);

static void shifted(int sd, short args, void *cbdata)
{
    shift_t *s = (shift_t *) cbdata;
    (void) sd;
    (void) args;
    s->fn(s->arg);
    PMIX_WAKEUP_THREAD(&s->lock);
}

static void on_progress(void (*fn)(void *), void *arg)
{
    shift_t *s = PMIX_NEW(shift_t);

    PMIX_CONSTRUCT_LOCK(&s->lock);
    s->fn = fn;
    s->arg = arg;
    PMIX_THREADSHIFT(s, shifted);
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    PMIX_RELEASE(s);
}

static void nothing(void *arg)
{
    (void) arg;
}

/* wait for everything already posted to the monitor thread */
static void monitor_barrier(void)
{
    pmix_event_base_t *fbase = pmix_psensor_base.evbase;
    shift_t *s;

    if (NULL == fbase) {
        return;
    }
    s = PMIX_NEW(shift_t);
    PMIX_CONSTRUCT_LOCK(&s->lock);
    s->fn = nothing;
    s->arg = NULL;
    pmix_event_assign(&s->ev, fbase, -1, EV_WRITE, shifted, s);
    PMIX_POST_OBJECT(s);
    pmix_event_active(&s->ev, EV_WRITE, 1);
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    PMIX_RELEASE(s);
}

/* ------------------------------------------------------------------ */
/* the job and peers                                                   */
/* ------------------------------------------------------------------ */

static pmix_status_t reg(const char *name)
{
    pmix_info_t info[4];
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = 2;
    size_t n;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,1", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &nprocs, PMIX_UINT32);
    free(noderegex);
    free(ppnregex);
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, 2, info, 4, NULL, NULL);
    for (n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return (PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc;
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

/* a connected client of ours, as far as the server's tables go */
static pmix_peer_t *make_peer(const char *nsname, pmix_rank_t rank, uid_t uid, gid_t gid)
{
    pmix_namespace_t *nptr;
    pmix_peer_t *p;

    nptr = find_ns(nsname);
    if (NULL == nptr) {
        return NULL;
    }
    if (NULL == nptr->compat.bfrops) {
        memcpy(&nptr->compat, &pmix_globals.mypeer->nptr->compat, sizeof(pmix_personality_t));
    }
    p = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    p->nptr = nptr;
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(pmix_proc_type_t));
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nsname);
    p->info->pname.rank = rank;
    p->info->uid = uid;
    p->info->gid = gid;
    p->sd = -1;
    p->index = pmix_pointer_array_add(&pmix_server_globals.clients, p);
    return p;
}

static void drop_peer(pmix_peer_t *p)
{
    pmix_pointer_array_set_item(&pmix_server_globals.clients, p->index, NULL);
    PMIX_RELEASE(p);
}

/* ------------------------------------------------------------------ */
/* starting and stopping monitors, on the progress thread              */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_peer_t *peer;
    const char *file;     // a file monitor of this path; NULL - a heartbeat
    pmix_status_t code;   // the status the monitor raises
    uint32_t interval;
    pmix_status_t rc;
} start_t;

static void do_start(void *arg)
{
    start_t *st = (start_t *) arg;
    pmix_info_t monitor, dirs[4];
    pmix_data_range_t range = PMIX_RANGE_LOCAL;
    bool yes = true;
    size_t n, ndirs;

    if (NULL != st->file) {
        PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_FILE, st->file, PMIX_STRING);
        PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_FILE_MODIFY, &yes, PMIX_BOOL);
        PMIX_INFO_LOAD(&dirs[1], PMIX_MONITOR_FILE_CHECK_TIME, &st->interval, PMIX_UINT32);
        PMIX_INFO_LOAD(&dirs[2], PMIX_RANGE, &range, PMIX_DATA_RANGE);
        ndirs = 3;
    } else {
        PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_HEARTBEAT, NULL, PMIX_POINTER);
        PMIX_INFO_LOAD(&dirs[0], PMIX_MONITOR_HEARTBEAT_TIME, &st->interval, PMIX_UINT32);
        PMIX_INFO_LOAD(&dirs[1], PMIX_RANGE, &range, PMIX_DATA_RANGE);
        ndirs = 2;
    }
    st->rc = pmix_psensor.start(st->peer, st->code, &monitor, dirs, ndirs);
    PMIX_INFO_DESTRUCT(&monitor);
    for (n = 0; n < ndirs; n++) {
        PMIX_INFO_DESTRUCT(&dirs[n]);
    }
}

static pmix_status_t start_one(pmix_peer_t *peer, const char *file, pmix_status_t code,
                               uint32_t interval)
{
    start_t st;

    st.peer = peer;
    st.file = file;
    st.code = code;
    st.interval = interval;
    st.rc = PMIX_ERROR;
    on_progress(do_start, &st);
    return st.rc;
}

static void do_stop(void *arg)
{
    (void) pmix_psensor.stop((pmix_peer_t *) arg, NULL);
}

/* stop every monitor peer holds, and let the removal land on the
 * monitor thread */
static void stop_all(pmix_peer_t *peer)
{
    on_progress(do_stop, peer);
    on_progress(nothing, NULL);
    monitor_barrier();
}

/* ------------------------------------------------------------------ */

static void alert(size_t evhdlr_registration_id, pmix_status_t status,
                  const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                  pmix_info_t results[], size_t nresults,
                  pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void) evhdlr_registration_id;
    (void) source;
    (void) info;
    (void) ninfo;
    (void) results;
    (void) nresults;
    if (CODE_OWNED == status) {
        ++owned_alerts;
    } else if (CODE_UNOWNED == status) {
        ++unowned_alerts;
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* A file that never changes alerts its owner's monitor; the same file
 * watched for another user never alerts, though its monitor starts */
static void test_owner(pmix_peer_t *me, pmix_peer_t *stranger, const char *path)
{
    pmix_status_t codes[2] = {CODE_OWNED, CODE_UNOWNED};
    pmix_status_t rc;
    int k;

    rc = PMIx_Register_event_handler(codes, 2, NULL, 0, alert, NULL, NULL);
    if (0 > rc) {
        report("register the alert handler", 0);
        return;
    }

    report("a monitor of a file the requester owns starts",
           PMIX_SUCCESS == start_one(me, path, CODE_OWNED, 1));
    report("a monitor of another user's file starts all the same",
           PMIX_SUCCESS == start_one(stranger, path, CODE_UNOWNED, 1));

    /* the owner's alert is the sentinel: once it has fired, the other
     * monitor has had every sample it needed to fire as well */
    for (k = 0; k < 100 && 0 == owned_alerts; k++) {
        usleep(100000);
    }
    usleep(2500000);
    report("the owner's monitor of an unchanging file alerts", 1 == owned_alerts);
    report("another user's monitor of the same file never alerts", 0 == unowned_alerts);
    stop_all(stranger);
}

/* each process may hold only so many monitors, of either kind */
static void test_cap(pmix_peer_t *me, pmix_peer_t *other, const char *path)
{
    int k, max = pmix_psensor_base.max_per_peer;
    bool ok = true;

    for (k = 0; k < max; k++) {
        /* alternate the kinds - the cap counts both */
        if (PMIX_SUCCESS != start_one(me, (k % 2) ? NULL : path, PMIX_SUCCESS, 3600)) {
            ok = false;
        }
    }
    report("a process may hold up to the limit of monitors", ok);
    report("a file monitor past the limit is refused",
           PMIX_ERR_OUT_OF_RESOURCE == start_one(me, path, PMIX_SUCCESS, 3600));
    report("a heartbeat monitor past the limit is refused",
           PMIX_ERR_OUT_OF_RESOURCE == start_one(me, NULL, PMIX_SUCCESS, 3600));
    report("another process is not held to the first one's limit",
           PMIX_SUCCESS == start_one(other, path, PMIX_SUCCESS, 3600));

    stop_all(me);
    report("stopping a process's monitors frees its limit",
           PMIX_SUCCESS == start_one(me, path, PMIX_SUCCESS, 3600));
    stop_all(me);
    stop_all(other);

    me->closed = true;
    report("a process whose connection has closed may start none",
           PMIX_ERR_LOST_CONNECTION == start_one(me, path, PMIX_SUCCESS, 3600) &&
               PMIX_ERR_LOST_CONNECTION == start_one(me, NULL, PMIX_SUCCESS, 3600));
    me->closed = false;
}

/* A stand-in for a stat() that does not return: it holds the monitor
 * thread until told to let go */
static volatile int hold_monitor_thread = 0;
static volatile int monitor_thread_held = 0;
static volatile int progress_ran = 0;

static void blocker(int sd, short args, void *cbdata)
{
    (void) sd;
    (void) args;
    (void) cbdata;
    monitor_thread_held = 1;
    while (hold_monitor_thread) {
        usleep(10000);
    }
}

static void mark_progress(void *arg)
{
    (void) arg;
    progress_ran = 1;
}

/* the monitors' thread is their own: holding it up does not hold up the
 * server */
static void test_isolation(void)
{
    pmix_event_base_t *fbase = pmix_psensor_base.evbase;
    pmix_event_t ev;
    shift_t *s;
    int k;

    report("monitors run on a thread of their own",
           NULL != fbase && pmix_globals.evbase != fbase);
    if (NULL == fbase) {
        return;
    }

    hold_monitor_thread = 1;
    pmix_event_assign(&ev, fbase, -1, EV_WRITE, blocker, NULL);
    pmix_event_active(&ev, EV_WRITE, 1);
    for (k = 0; k < 200 && !monitor_thread_held; k++) {
        usleep(10000);
    }

    /* the server's progress thread must still answer */
    s = PMIX_NEW(shift_t);
    PMIX_CONSTRUCT_LOCK(&s->lock);
    s->fn = mark_progress;
    s->arg = NULL;
    PMIX_THREADSHIFT(s, shifted);
    for (k = 0; k < 200 && !progress_ran; k++) {
        usleep(10000);
    }
    report("a monitor thread that is held up does not hold up the server",
           monitor_thread_held && progress_ran);

    hold_monitor_thread = 0;
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    PMIX_RELEASE(s);
    monitor_barrier();
}

/* ------------------------------------------------------------------ */
/* what an alert carries                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    volatile int fired;
    int nid;
    char id[64];
    bool heartbeat;
    char file[256];
    bool fsize, faccess, fmod;
    int ntime, ndrops, nmissed;
    uint32_t time, drops, missed;
} alert_seen_t;

static alert_seen_t seen_hb, seen_hb_noid, seen_file;

static void read_u32(const pmix_info_t *info, int *count, uint32_t *val)
{
    ++(*count);
    if (PMIX_SUCCESS != PMIx_Value_get_number(&info->value, val, PMIX_UINT32)) {
        *val = UINT32_MAX;
    }
}

/* the info is the library's only for the duration of the call, so what
 * is wanted is copied out here */
static void info_alert(size_t evhdlr_registration_id, pmix_status_t status,
                       const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                       pmix_info_t results[], size_t nresults,
                       pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    alert_seen_t *a = NULL;
    size_t n;

    (void) evhdlr_registration_id;
    (void) source;
    (void) results;
    (void) nresults;
    if (CODE_HB == status) {
        a = &seen_hb;
    } else if (CODE_HB_NOID == status) {
        a = &seen_hb_noid;
    } else if (CODE_FILE == status) {
        a = &seen_file;
    }
    if (NULL != a && 0 == a->fired) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_ID)) {
                ++a->nid;
                if (PMIX_STRING == info[n].value.type && NULL != info[n].value.data.string) {
                    snprintf(a->id, sizeof(a->id), "%s", info[n].value.data.string);
                }
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_HEARTBEAT)) {
                a->heartbeat = PMIX_INFO_TRUE(&info[n]);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_HEARTBEAT_TIME) ||
                       PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE_CHECK_TIME)) {
                read_u32(&info[n], &a->ntime, &a->time);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_HEARTBEAT_DROPS) ||
                       PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE_DROPS)) {
                read_u32(&info[n], &a->ndrops, &a->drops);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_HEARTBEAT_MISSED) ||
                       PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE_MISSED)) {
                read_u32(&info[n], &a->nmissed, &a->missed);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE)) {
                if (PMIX_STRING == info[n].value.type && NULL != info[n].value.data.string) {
                    snprintf(a->file, sizeof(a->file), "%s", info[n].value.data.string);
                }
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE_SIZE)) {
                a->fsize = PMIX_INFO_TRUE(&info[n]);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE_ACCESS)) {
                a->faccess = PMIX_INFO_TRUE(&info[n]);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_MONITOR_FILE_MODIFY)) {
                a->fmod = PMIX_INFO_TRUE(&info[n]);
            }
        }
    }
    if (NULL != a) {
        ++a->fired;
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* a monitor started with every directive given here */
typedef struct {
    pmix_peer_t *peer;
    pmix_info_t *monitor;
    pmix_info_t *dirs;
    size_t ndirs;
    pmix_status_t code;
    pmix_status_t rc;
} start_full_t;

static void do_start_full(void *arg)
{
    start_full_t *st = (start_full_t *) arg;

    st->rc = pmix_psensor.start(st->peer, st->code, st->monitor, st->dirs, st->ndirs);
}

/* a heartbeat monitor raising its alert at range, or with no PMIX_RANGE
 * if range is NULL */
static pmix_status_t start_heartbeat_at(pmix_peer_t *peer, pmix_status_t code, const char *id,
                                        uint32_t interval, uint32_t drops,
                                        const pmix_data_range_t *range)
{
    pmix_info_t monitor, dirs[4];
    start_full_t st;
    size_t n = 0;

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_HEARTBEAT, NULL, PMIX_POINTER);
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_HEARTBEAT_TIME, &interval, PMIX_UINT32);
    ++n;
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_HEARTBEAT_DROPS, &drops, PMIX_UINT32);
    ++n;
    if (NULL != range) {
        PMIX_INFO_LOAD(&dirs[n], PMIX_RANGE, range, PMIX_DATA_RANGE);
        ++n;
    }
    if (NULL != id) {
        PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_ID, id, PMIX_STRING);
        ++n;
    }
    st.peer = peer;
    st.monitor = &monitor;
    st.dirs = dirs;
    st.ndirs = n;
    st.code = code;
    st.rc = PMIX_ERROR;
    on_progress(do_start_full, &st);
    PMIX_INFO_DESTRUCT(&monitor);
    while (0 < n) {
        --n;
        PMIX_INFO_DESTRUCT(&dirs[n]);
    }
    return st.rc;
}

static pmix_status_t start_heartbeat(pmix_peer_t *peer, pmix_status_t code, const char *id,
                                     uint32_t interval, uint32_t drops)
{
    pmix_data_range_t range = PMIX_RANGE_LOCAL;

    return start_heartbeat_at(peer, code, id, interval, drops, &range);
}

static pmix_status_t start_file(pmix_peer_t *peer, pmix_status_t code, const char *id,
                                const char *path, uint32_t interval, uint32_t drops)
{
    pmix_info_t monitor, dirs[6];
    pmix_data_range_t range = PMIX_RANGE_LOCAL;
    bool yes = true;
    start_full_t st;
    size_t n = 0;

    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_FILE, path, PMIX_STRING);
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_FILE_SIZE, &yes, PMIX_BOOL);
    ++n;
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_FILE_MODIFY, &yes, PMIX_BOOL);
    ++n;
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_FILE_CHECK_TIME, &interval, PMIX_UINT32);
    ++n;
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_FILE_DROPS, &drops, PMIX_UINT32);
    ++n;
    PMIX_INFO_LOAD(&dirs[n], PMIX_RANGE, &range, PMIX_DATA_RANGE);
    ++n;
    PMIX_INFO_LOAD(&dirs[n], PMIX_MONITOR_ID, id, PMIX_STRING);
    ++n;
    st.peer = peer;
    st.monitor = &monitor;
    st.dirs = dirs;
    st.ndirs = n;
    st.code = code;
    st.rc = PMIX_ERROR;
    on_progress(do_start_full, &st);
    PMIX_INFO_DESTRUCT(&monitor);
    while (0 < n) {
        --n;
        PMIX_INFO_DESTRUCT(&dirs[n]);
    }
    return st.rc;
}

static void wait_alert(alert_seen_t *a)
{
    int k;

    for (k = 0; k < 150 && 0 == a->fired; k++) {
        usleep(100000);
    }
}

/* each alert says which monitor it is and what it saw */
static void test_alert_info(pmix_peer_t *me, const char *path)
{
    pmix_status_t codes[3] = {CODE_HB, CODE_HB_NOID, CODE_FILE};
    pmix_status_t rc;

    memset(&seen_hb, 0, sizeof(seen_hb));
    memset(&seen_hb_noid, 0, sizeof(seen_hb_noid));
    memset(&seen_file, 0, sizeof(seen_file));
    rc = PMIx_Register_event_handler(codes, 3, NULL, 0, info_alert, NULL, NULL);
    if (0 > rc) {
        report("register the alert-info handler", 0);
        return;
    }

    /* no beats ever arrive: one missed window is allowed, the second trips */
    report("a heartbeat monitor with an ID starts",
           PMIX_SUCCESS == start_heartbeat(me, CODE_HB, "pss-hb", 1, 1));
    report("a heartbeat monitor without an ID starts",
           PMIX_SUCCESS == start_heartbeat(me, CODE_HB_NOID, NULL, 1, 0));
    /* the file never changes: the first look is the baseline, and the
     * second missed check trips */
    report("a file monitor with an ID starts",
           PMIX_SUCCESS == start_file(me, CODE_FILE, "pss-file", path, 1, 2));

    wait_alert(&seen_hb);
    wait_alert(&seen_hb_noid);
    wait_alert(&seen_file);

    report("the heartbeat monitor alerts", 0 < seen_hb.fired);
    report("its alert names the monitor's ID",
           1 == seen_hb.nid && 0 == strcmp(seen_hb.id, "pss-hb"));
    report("its alert says it is a heartbeat monitor", seen_hb.heartbeat);
    report("its alert carries the interval", 1 == seen_hb.ntime && 1 == seen_hb.time);
    report("its alert carries the threshold", 1 == seen_hb.ndrops && 1 == seen_hb.drops);
    report("its alert carries the beats missed", 1 == seen_hb.nmissed && 2 == seen_hb.missed);

    report("the heartbeat monitor without an ID alerts", 0 < seen_hb_noid.fired);
    report("its alert names no ID", 0 == seen_hb_noid.nid);
    report("its alert carries its settings and the beats missed",
           seen_hb_noid.heartbeat && 1 == seen_hb_noid.time && 0 == seen_hb_noid.drops &&
               1 == seen_hb_noid.nmissed && 1 == seen_hb_noid.missed);

    report("the file monitor alerts", 0 < seen_file.fired);
    report("its alert names the monitor's ID",
           1 == seen_file.nid && 0 == strcmp(seen_file.id, "pss-file"));
    report("its alert names the file", 0 == strcmp(seen_file.file, path));
    report("its alert carries the checks asked for, and no other",
           seen_file.fsize && seen_file.fmod && !seen_file.faccess);
    report("its alert carries the check interval", 1 == seen_file.ntime && 1 == seen_file.time);
    report("its alert carries the threshold", 1 == seen_file.ndrops && 2 == seen_file.drops);
    report("its alert carries the checks missed",
           1 == seen_file.nmissed && 2 == seen_file.missed);

    stop_all(me);
}

static volatile int who_fired = 0;
static volatile int norange_fired = 0;
static volatile int plocal_fired = 0;
static volatile int who_nuid = 0;
static uint32_t who_uid = UINT32_MAX;

static void who_alert(size_t evhdlr_registration_id, pmix_status_t status,
                      const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                      pmix_info_t results[], size_t nresults,
                      pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    size_t n;

    (void) evhdlr_registration_id;
    (void) source;
    (void) results;
    (void) nresults;
    if (CODE_WHO == status && 0 == who_fired) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_USERID)) {
                ++who_nuid;
                if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &who_uid,
                                                          PMIX_UINT32)) {
                    who_uid = UINT32_MAX;
                }
            }
        }
        ++who_fired;
    } else if (CODE_NORANGE == status) {
        ++norange_fired;
    } else if (CODE_PLOCAL == status) {
        ++plocal_fired;
    }
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* An alert is raised as the requester's: it carries the requester's user,
 * not this server's. One with no PMIX_RANGE goes to the requester alone,
 * so this server's handler never sees it, and so does one asked for at
 * PMIX_RANGE_PROC_LOCAL: the requester's own process. Against an unfixed
 * library the alert carried the server's user, with no range went to the
 * requester's whole namespace - this server's handler included - and at
 * PMIX_RANGE_PROC_LOCAL went to this server's handlers alone */
static void test_requester(pmix_peer_t *me, pmix_peer_t *stranger)
{
    pmix_status_t codes[3] = {CODE_WHO, CODE_NORANGE, CODE_PLOCAL};
    pmix_data_range_t local = PMIX_RANGE_LOCAL;
    pmix_data_range_t plocal = PMIX_RANGE_PROC_LOCAL;
    pmix_status_t rc;
    int k;

    rc = PMIx_Register_event_handler(codes, 3, NULL, 0, who_alert, NULL, NULL);
    if (0 > rc) {
        report("register the requester handler", 0);
        return;
    }
    /* both trip at the end of the first empty window */
    report("another user's heartbeat monitor starts",
           PMIX_SUCCESS == start_heartbeat_at(stranger, CODE_WHO, NULL, 1, 0, &local));
    report("a heartbeat monitor with no range starts",
           PMIX_SUCCESS == start_heartbeat_at(me, CODE_NORANGE, NULL, 1, 0, NULL));
    report("a heartbeat monitor at the requester's own process starts",
           PMIX_SUCCESS == start_heartbeat_at(me, CODE_PLOCAL, NULL, 1, 0, &plocal));
    for (k = 0; k < 150 && 0 == who_fired; k++) {
        usleep(100000);
    }
    /* the two run on one timer interval: give the second two more */
    usleep(2000000);

    report("the other user's monitor alerts", 0 < who_fired);
    report("its alert carries that user, once",
           1 == who_nuid && (uint32_t) stranger->info->uid == who_uid);
    report("the monitor with no range does not alert this server", 0 == norange_fired);
    report("nor does the one at the requester's own process", 0 == plocal_fired);

    stop_all(stranger);
    stop_all(me);
}

/* ------------------------------------------------------------------ */
/* a process that leaves                                               */
/* ------------------------------------------------------------------ */

/* a peer that says which thread destructed it */
typedef struct {
    pmix_peer_t super;
    volatile int *gone;
    pthread_t *by;
} watched_peer_t;

static void watched_con(watched_peer_t *p)
{
    p->gone = NULL;
    p->by = NULL;
}
static void watched_des(watched_peer_t *p)
{
    if (NULL != p->gone) {
        *p->by = pthread_self();
        *p->gone = 1;
    }
}
static PMIX_CLASS_INSTANCE(watched_peer_t, pmix_peer_t, watched_con, watched_des);

static void who_am_i(void *arg)
{
    *(pthread_t *) arg = pthread_self();
}

static void test_last_reference(const char *path)
{
    static volatile int gone = 0;
    static pthread_t by;
    pmix_event_t block;
    pthread_t progress;
    watched_peer_t *w;
    pmix_peer_t *like;
    bool ok;
    int n;

    on_progress(who_am_i, &progress);
    like = make_peer(NS_MINE, 0, geteuid(), getegid());
    w = PMIX_NEW(watched_peer_t);
    PMIX_RETAIN(like->nptr);
    w->super.nptr = like->nptr;
    PMIX_RETAIN(like->info);
    w->super.info = like->info;
    w->super.sd = -1;
    w->gone = &gone;
    w->by = &by;
    ok = (PMIX_SUCCESS == start_one(&w->super, path, CODE_OWNED, 60) &&
          PMIX_SUCCESS == start_one(&w->super, NULL, CODE_OWNED, 60));
    monitor_barrier();

    /* hold the monitor thread, so that ours is not the last reference */
    hold_monitor_thread = 1;
    monitor_thread_held = 0;
    pmix_event_assign(&block, pmix_psensor_base.evbase, -1, EV_WRITE, blocker, NULL);
    pmix_event_active(&block, EV_WRITE, 1);
    for (n = 0; n < 1000 && 0 == monitor_thread_held; n++) {
        usleep(5000);
    }
    on_progress(do_stop, w);
    PMIX_RELEASE(w);
    ok = ok && 0 == gone;
    hold_monitor_thread = 0;
    for (n = 0; n < 1000 && 0 == gone; n++) {
        usleep(5000);
    }
    report("a process whose monitors held it last is let go", ok && 1 == gone);
    report("on the library's progress thread", 1 == gone && 0 != pthread_equal(progress, by));
    drop_peer(like);
}

static void do_reap(void *arg)
{
    pmix_peer_t *p = (pmix_peer_t *) arg;

    /* the peer is freed with its connection */
    PMIX_RETAIN(p);
    (void) pmix_ptl_base_reap_if_closed(p);
}

/* a tool whose connection closes with a monitor running */
static void test_tool_leaves(void)
{
    pmix_peer_t *tool;
    int sv[2];
    bool ok;

    tool = make_peer(NS_MINE, 0, geteuid(), getegid());
    if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        report("a socket for the tool", 0);
        return;
    }
    PMIX_SET_PEER_TYPE(tool, PMIX_PROC_TOOL);
    tool->sd = sv[0];
    ok = (PMIX_SUCCESS == start_one(tool, NULL, CODE_OWNED, 60));
    monitor_barrier();
    ok = ok && 1 == pmix_list_get_size(&pmix_psensor_base.claims);
    close(sv[1]);
    on_progress(do_reap, tool);
    monitor_barrier();
    on_progress(nothing, NULL);
    report("a tool's monitors end when it leaves",
           ok && 0 == pmix_list_get_size(&pmix_psensor_base.claims));
    stop_all(tool);
    PMIX_RELEASE(tool);
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_peer_t *me, *stranger, *other;
    char dir[] = "/tmp/pss.XXXXXX";
    char path[64];
    FILE *fp;
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "psensor_scope: what a liveness monitor may watch\n");

    if (NULL == mkdtemp(dir)) {
        fprintf(stderr, "could not make a directory\n");
        return 1;
    }
    snprintf(path, sizeof(path), "%s/watched", dir);
    fp = fopen(path, "w");
    if (NULL == fp) {
        fprintf(stderr, "could not make the watched file\n");
        return 1;
    }
    fprintf(fp, "unchanging\n");
    fclose(fp);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    if (PMIX_SUCCESS != reg(NS_MINE)) {
        fprintf(stderr, "could not register the job\n");
        PMIx_server_finalize();
        return 1;
    }
    me = make_peer(NS_MINE, 0, geteuid(), getegid());
    stranger = make_peer(NS_MINE, 1, geteuid() + 1, getegid() + 1);
    other = make_peer(NS_MINE, 1, geteuid(), getegid());
    if (NULL == me || NULL == stranger || NULL == other) {
        fprintf(stderr, "could not create the requesters\n");
        PMIx_server_finalize();
        return 1;
    }

    report("no monitor thread before the first monitor", NULL == pmix_psensor_base.evbase);
    test_owner(me, stranger, path);
    test_isolation();
    test_cap(me, other, path);
    test_alert_info(me, path);
    test_requester(me, stranger);
    test_last_reference(path);
    test_tool_leaves();

    drop_peer(other);
    drop_peer(stranger);
    drop_peer(me);
    PMIx_server_finalize();
    unlink(path);
    rmdir(dir);

    fprintf(stdout, "psensor_scope: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
