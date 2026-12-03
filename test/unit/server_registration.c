/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit tests for src/server/pmix_server_registration.c.
 *
 * Five behaviors, each of which was wrong and none of which any other
 * suite reaches:
 *
 *   1. PMIX_REGISTER_NODATA suppresses the *data* half of a registration
 *      and nothing else. The call still carries nlocalprocs, which is
 *      exactly what a pending collective is waiting on - and the two
 *      sweeps at the foot of _register_nspace have no other callers in
 *      the tree, so nothing later re-drives them. Returning early on the
 *      directive left every tracker naming the namespace incomplete for
 *      the life of the server.
 *
 *   2. An empty namespace is a wildcard, not a no-op. PMIX_CHECK_NSPACE
 *      answers true whenever either name is NULL or empty, and
 *      _deregister_nspace was the one lookup in the file using it - so
 *      PMIx_server_deregister_nspace("") tore down whichever namespace
 *      sat first on pmix_globals.nspaces. The entry points now refuse an
 *      empty name and the handler compares exactly.
 *
 *   3. A PMIX_PROC_INFO_ARRAY says which proc it describes with a
 *      PMIX_RANK or a PMIX_PROCID, in any position. The update path read
 *      iptr[0].value.data.rank outright, so a host that identified the
 *      proc any other way had its data stored against whatever the first
 *      element's union happened to hold.
 *
 *   4. pmix_globals.iof_requests holds entries this process registered
 *      itself, whose requestor is NULL. pmix_server_purge_events treated
 *      those as corrupt and freed them, so a launcher lost its own IOF
 *      registration the first time any local client finalized.
 *
 *   5. All four entry points screen the *server* library's init flag.
 *      pmix_globals.initialized is set by PMIx_Init and PMIx_tool_init
 *      too, and _register_nspace walks pmix_server_globals.collectives,
 *      which is only PMIX_LIST_STATIC_INIT until PMIx_server_init runs -
 *      a NULL sentinel, so the walk dereferences NULL. That crash lands
 *      on the progress thread after the call returned, so those cases run
 *      in a forked child.
 *
 *   6. A host may give a job's PMIX_USERID and PMIX_GRPID by name. They
 *      are resolved when the namespace is registered, so what is stored -
 *      and what a process later reads back - is the number. A name that
 *      does not resolve fails the registration.
 *
 *   7. A registration that carries a job's data gives the job's size
 *      (PMIX_JOB_SIZE), at the top level or inside PMIX_JOB_INFO_ARRAY.
 *      One that does not is refused with PMIX_ERR_BAD_PARAM and changes
 *      nothing the server held. A PMIX_REGISTER_NODATA registration
 *      carries no data and need not give it; the update that later
 *      brings that job's data must.
 *
 *   8. PMIX_NSPACE_UPDATE set true makes a registration an update. Its
 *      nlocalprocs, when zero or more, is the namespace's new local count,
 *      and a negative one leaves the count as it was. A negative
 *      nlocalprocs is still an update when the attribute is absent; the attribute set
 *      false with a negative count is refused, as is a value that is not
 *      a bool. The attribute is not stored as job data, and the host's
 *      array is left as it was.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "include/pmix_tool.h"

#include "src/include/pmix_globals.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"

#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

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

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        ++nfail;
    }
}

/* PMIx_Store_internal blocks on the progress thread, so anything queued
 * ahead of it has run by the time it returns. Same idiom as
 * test/unit/server_fence.c. */
static void progress_barrier(void)
{
    pmix_value_t v;

    PMIX_VALUE_LOAD(&v, "barrier", PMIX_STRING);
    PMIx_Store_internal(&pmix_globals.myid, "server-reg-ut.barrier", &v);
    PMIX_VALUE_DESTRUCT(&v);
}

static pmix_lock_t oplock;
static pmix_status_t opstatus = PMIX_ERR_NOT_SUPPORTED;

static void opcbfunc(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(cbdata);

    opstatus = status;
    PMIX_WAKEUP_THREAD(&oplock);
}

/* ------------------------------------------------------------------ *
 * 1. the NODATA sweep
 * ------------------------------------------------------------------ */

#define NODATANS "regut-nodata"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_server_trkr_t *trk;
} trkbuild_t;

/* new_tracker touches pmix_server_globals.collectives, so it runs on the
 * progress thread. */
static void build_tracker(int sd, short args, void *cbdata)
{
    trkbuild_t *b = (trkbuild_t *) cbdata;
    pmix_proc_t procs[1];

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_LOAD_PROCID(&procs[0], NODATANS, PMIX_RANK_WILDCARD);
    b->trk = pmix_server_new_tracker(NULL, procs, 1, PMIX_FENCENB_CMD);

    PMIX_WAKEUP_THREAD(&b->lock);
}

static void drop_tracker(int sd, short args, void *cbdata)
{
    trkbuild_t *b = (trkbuild_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* unlink before releasing - being on the list is not a reference */
    pmix_list_remove_item(&pmix_server_globals.collectives, &b->trk->super);
    PMIX_RELEASE(b->trk);

    PMIX_WAKEUP_THREAD(&b->lock);
}

/* ------------------------------------------------------------------ *
 * 3. reading a proc-info array back out of the datastore
 * ------------------------------------------------------------------ */

#define UPDNS "regut-update"
#define UPDHOST "regut-node-7"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t status;
    char *host;
} fetchchk_t;

static void fetch_hostname(int sd, short args, void *cbdata)
{
    fetchchk_t *f = (fetchchk_t *) cbdata;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    /* the update files a rank's array where registration files the
     * same data, and PMIX_GLOBAL reads there first */
    PMIX_LOAD_PROCID(&proc, UPDNS, 1);
    cb.proc = &proc;
    cb.key = PMIX_HOSTNAME;
    cb.scope = PMIX_GLOBAL;
    PMIX_GDS_FETCH_KV(f->status, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == f->status) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type
            && NULL != kv->value->data.string) {
            f->host = strdup(kv->value->data.string);
        }
    }
    cb.proc = NULL;
    cb.key = NULL;
    PMIX_DESTRUCT(&cb);

    PMIX_WAKEUP_THREAD(&f->lock);
}

/* ------------------------------------------------------------------ *
 * 6. a job's user and group given by name
 * ------------------------------------------------------------------ */

#define IDNS "regut-idname"

/* the job-size cases */
#define JSNS_NONE   "regut-js-none"
#define JSNS_DATA   "regut-js-data"
#define JSNS_ARRAY  "regut-js-array"
#define JSNS_HELD   "regut-js-held"
#define JSNS_NODATA "regut-js-nodata"
#define JSKEY       "regut.js.key"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *key;
    bool found;
    pmix_data_type_t type;
    uint32_t id;
} idchk_t;

static void fetch_jobid(int sd, short args, void *cbdata)
{
    idchk_t *c = (idchk_t *) cbdata;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, IDNS, PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = (char *) c->key;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == rc) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv && NULL != kv->value) {
            c->found = true;
            c->type = kv->value->type;
            if (PMIX_UINT32 == kv->value->type) {
                c->id = kv->value->data.uint32;
            }
        }
    }
    cb.proc = NULL;
    cb.key = NULL;
    PMIX_DESTRUCT(&cb);

    PMIX_WAKEUP_THREAD(&c->lock);
}

static void check_stored_id(const char *key, uint32_t *id, bool *isnum)
{
    idchk_t c;

    memset(&c, 0, sizeof(c));
    c.key = key;
    PMIX_CONSTRUCT_LOCK(&c.lock);
    PMIX_THREADSHIFT(&c, fetch_jobid);
    PMIX_WAIT_THREAD(&c.lock);
    PMIX_DESTRUCT_LOCK(&c.lock);
    *isnum = c.found && PMIX_UINT32 == c.type;
    *id = c.id;
}

/* ------------------------------------------------------------------ *
 * 8. PMIX_NSPACE_UPDATE
 * ------------------------------------------------------------------ */

#define UANS      "regut-updattr"
#define UANS_NONE "regut-updattr-none"
#define UANS_REG  "regut-updattr-reg"
#define UAKEY     "regut.updattr.key"

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    const char *nspace;
    const char *key;
    bool found;
    pmix_data_type_t type;
    uint32_t val;
} jobkey_t;

static void fetch_job_key(int sd, short args, void *cbdata)
{
    jobkey_t *c = (jobkey_t *) cbdata;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, c->nspace, PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = (char *) c->key;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == rc) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv && NULL != kv->value) {
            c->found = true;
            c->type = kv->value->type;
            if (PMIX_UINT32 == kv->value->type) {
                c->val = kv->value->data.uint32;
            }
        }
    }
    cb.proc = NULL;
    cb.key = NULL;
    PMIX_DESTRUCT(&cb);

    PMIX_WAKEUP_THREAD(&c->lock);
}

/* whether the job-level key is stored for nspace, and its value when it
 * is a uint32 */
static bool job_key(const char *nspace, const char *key, uint32_t *val)
{
    jobkey_t c;

    memset(&c, 0, sizeof(c));
    c.nspace = nspace;
    c.key = key;
    PMIX_CONSTRUCT_LOCK(&c.lock);
    PMIX_THREADSHIFT(&c, fetch_job_key);
    PMIX_WAIT_THREAD(&c.lock);
    PMIX_DESTRUCT_LOCK(&c.lock);
    if (NULL != val) {
        *val = (c.found && PMIX_UINT32 == c.type) ? c.val : 0;
    }
    return c.found;
}

/* the namespace object, read after a progress_barrier() */
static pmix_namespace_t *find_nspace(const char *nspace)
{
    pmix_namespace_t *tmp;

    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, nspace)) {
            return tmp;
        }
    }
    return NULL;
}

static void test_nspace_update_attr(void)
{
    pmix_nspace_t ns;
    pmix_namespace_t *nptr;
    pmix_info_t upd[2], reg[2];
    pmix_status_t rc;
    uint32_t val, got;
    bool flag;

    /* the namespace the updates revise: two local procs */
    PMIX_LOAD_NSPACE(ns, UANS);
    rc = PMIx_server_register_nspace(ns, 2, js_info(4), 1, NULL, NULL);
    report("updattr: the namespace registers",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    progress_barrier();

    /* the attribute makes it an update, whatever the count - and a count
     * of zero or more is the namespace's new local count */
    flag = true;
    val = 11;
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&upd[1], UAKEY, &val, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, 7, upd, 2, NULL, NULL);
    report("updattr: an update by attribute with a positive count is accepted",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    progress_barrier();
    report("updattr: ...stores the value it carries",
           job_key(UANS, UAKEY, &got) && 11 == got);
    nptr = find_nspace(UANS);
    /* the 2 the registration counted are its own; the room is the 5 the
     * update adds */
    report("updattr: ...and sets the local count to the one it gives",
           NULL != nptr && 7 == nptr->nlocalprocs && 5 == nptr->grow_room &&
           !nptr->all_registered);
    report("updattr: ...and the attribute is not stored as job data",
           !job_key(UANS, PMIX_NSPACE_UPDATE, NULL));
    report("updattr: ...and the host's array is left as it was",
           PMIX_CHECK_KEY(&upd[0], PMIX_NSPACE_UPDATE) && PMIX_BOOL == upd[0].value.type &&
           upd[0].value.data.flag && PMIX_CHECK_KEY(&upd[1], UAKEY) &&
           PMIX_UINT32 == upd[1].value.type && 11 == upd[1].value.data.uint32);
    PMIX_INFO_DESTRUCT(&upd[0]);
    PMIX_INFO_DESTRUCT(&upd[1]);

    /* a smaller count lowers it again: none of the ranks it dropped had
     * registered here */
    flag = true;
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    rc = PMIx_server_register_nspace(ns, 2, upd, 1, NULL, NULL);
    progress_barrier();
    nptr = find_nspace(UANS);
    report("updattr: a smaller count lowers the local count",
           (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) && NULL != nptr &&
           2 == nptr->nlocalprocs && 0 == nptr->grow_room && !nptr->all_registered);
    PMIX_INFO_DESTRUCT(&upd[0]);

    /* the attribute with no value is true; a negative count leaves the
     * local count as it is */
    val = 12;
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&upd[1], UAKEY, &val, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, -1, upd, 2, NULL, NULL);
    report("updattr: the attribute given with no value is an update",
           (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) &&
           job_key(UANS, UAKEY, &got) && 12 == got);
    PMIX_INFO_DESTRUCT(&upd[0]);
    PMIX_INFO_DESTRUCT(&upd[1]);
    progress_barrier();

    /* the attribute alone: an update carrying nothing */
    flag = true;
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    rc = PMIx_server_register_nspace(ns, -1, upd, 1, NULL, NULL);
    report("updattr: an update carrying only the attribute is accepted",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    progress_barrier();
    nptr = find_nspace(UANS);
    report("updattr: ...and changes nothing",
           NULL != nptr && 2 == nptr->nlocalprocs && job_key(UANS, UAKEY, &got) && 12 == got);

    /* the non-blocking form reports the same */
    PMIX_CONSTRUCT_LOCK(&oplock);
    opstatus = PMIX_ERR_NOT_SUPPORTED;
    rc = PMIx_server_register_nspace(ns, -1, upd, 1, opcbfunc, NULL);
    if (PMIX_SUCCESS == rc) {
        PMIX_WAIT_THREAD(&oplock);
    }
    PMIX_DESTRUCT_LOCK(&oplock);
    report("updattr: ...in the non-blocking form too",
           PMIX_SUCCESS == rc && PMIX_SUCCESS == opstatus);
    PMIX_INFO_DESTRUCT(&upd[0]);
    progress_barrier();

    /* an update of a namespace the server does not hold */
    flag = true;
    val = 1;
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&upd[1], UAKEY, &val, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, UANS_NONE);
    rc = PMIx_server_register_nspace(ns, 1, upd, 2, NULL, NULL);
    report("updattr: an update of an unknown namespace is not found",
           PMIX_ERR_NOT_FOUND == rc);
    progress_barrier();
    report("updattr: ...and leaves no namespace behind", NULL == find_nspace(UANS_NONE));
    PMIX_INFO_DESTRUCT(&upd[0]);
    PMIX_INFO_DESTRUCT(&upd[1]);

    /* false with a negative count is a conflict */
    flag = false;
    val = 13;
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&upd[1], UAKEY, &val, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, UANS);
    rc = PMIx_server_register_nspace(ns, -1, upd, 2, NULL, NULL);
    report("updattr: false with a negative count is refused", PMIX_ERR_BAD_PARAM == rc);
    progress_barrier();
    report("updattr: ...and changes nothing", job_key(UANS, UAKEY, &got) && 12 == got);
    PMIX_INFO_DESTRUCT(&upd[0]);
    PMIX_INFO_DESTRUCT(&upd[1]);

    /* a value that is not a bool */
    PMIX_INFO_LOAD(&upd[0], PMIX_NSPACE_UPDATE, "yes", PMIX_STRING);
    PMIX_INFO_LOAD(&upd[1], UAKEY, &val, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, -1, upd, 2, NULL, NULL);
    report("updattr: a value that is not a bool is refused", PMIX_ERR_BAD_PARAM == rc);
    progress_barrier();
    report("updattr: ...and changes nothing", job_key(UANS, UAKEY, &got) && 12 == got);
    PMIX_INFO_DESTRUCT(&upd[0]);
    PMIX_INFO_DESTRUCT(&upd[1]);

    /* the deprecated form, with no attribute, is still an update */
    val = 14;
    PMIX_INFO_LOAD(&upd[0], UAKEY, &val, PMIX_UINT32);
    rc = PMIx_server_register_nspace(ns, -1, upd, 1, NULL, NULL);
    report("updattr: a negative count with no attribute is still an update",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    progress_barrier();
    nptr = find_nspace(UANS);
    report("updattr: ...storing its value and leaving the count",
           job_key(UANS, UAKEY, &got) && 14 == got && NULL != nptr && 2 == nptr->nlocalprocs);
    PMIX_INFO_DESTRUCT(&upd[0]);

    /* true with a negative count agrees */
    flag = true;
    val = 15;
    PMIX_INFO_LOAD(&upd[0], UAKEY, &val, PMIX_UINT32);
    PMIX_INFO_LOAD(&upd[1], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    rc = PMIx_server_register_nspace(ns, -1, upd, 2, NULL, NULL);
    report("updattr: true with a negative count is an update",
           (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) &&
           job_key(UANS, UAKEY, &got) && 15 == got);
    PMIX_INFO_DESTRUCT(&upd[0]);
    PMIX_INFO_DESTRUCT(&upd[1]);
    progress_barrier();

    /* false is a registration, and the attribute is not stored */
    flag = false;
    PMIX_INFO_LOAD(&reg[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    val = 3;
    PMIX_INFO_LOAD(&reg[1], PMIX_JOB_SIZE, &val, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, UANS_REG);
    rc = PMIx_server_register_nspace(ns, 1, reg, 2, NULL, NULL);
    report("updattr: false with a count is a registration",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    progress_barrier();
    nptr = find_nspace(UANS_REG);
    report("updattr: ...that sets the local count", NULL != nptr && 1 == nptr->nlocalprocs);
    report("updattr: ...and stores the job's data", job_key(UANS_REG, PMIX_JOB_SIZE, &got) && 3 == got);
    report("updattr: ...but not the attribute", !job_key(UANS_REG, PMIX_NSPACE_UPDATE, NULL));
    PMIX_INFO_DESTRUCT(&reg[0]);
    PMIX_INFO_DESTRUCT(&reg[1]);

    /* an update is not a registration, so it need not give the job size;
     * a registration with the attribute false must */
    flag = false;
    PMIX_INFO_LOAD(&reg[0], PMIX_NSPACE_UPDATE, &flag, PMIX_BOOL);
    PMIX_LOAD_NSPACE(ns, UANS_NONE);
    rc = PMIx_server_register_nspace(ns, 1, reg, 1, NULL, NULL);
    report("updattr: a registration (false) with no job size is refused",
           PMIX_ERR_BAD_PARAM == rc);
    PMIX_INFO_DESTRUCT(&reg[0]);
    progress_barrier();
}

/* ------------------------------------------------------------------ *
 * 4. an IOF request this process registered itself
 * ------------------------------------------------------------------ */

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    int idx;
    bool survived;
} iofchk_t;

static void check_iof_purge(int sd, short args, void *cbdata)
{
    iofchk_t *c = (iofchk_t *) cbdata;
    pmix_iof_req_t *req;
    pmix_proc_t proc;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* the shape PMIx_IOF_pull leaves behind in a process that has an
     * upstream server of its own: no requestor peer, because the
     * registration was forwarded rather than served here */
    req = PMIX_NEW(pmix_iof_req_t);
    if (NULL == req) {
        c->idx = -1;
        PMIX_WAKEUP_THREAD(&c->lock);
        return;
    }
    req->channels = PMIX_FWD_STDOUT_CHANNEL;
    c->idx = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
    if (0 > c->idx) {
        PMIX_RELEASE(req);
        PMIX_WAKEUP_THREAD(&c->lock);
        return;
    }

    /* a namespace departing - the deregister path's own call */
    PMIX_LOAD_PROCID(&proc, "regut-someone-else", PMIX_RANK_WILDCARD);
    pmix_server_purge_events(NULL, &proc, PMIX_ERR_NOT_FOUND);

    c->survived = (req
                   == (pmix_iof_req_t *) pmix_pointer_array_get_item(
                       &pmix_globals.iof_requests, c->idx));
    if (c->survived) {
        pmix_pointer_array_set_item(&pmix_globals.iof_requests, c->idx, NULL);
        PMIX_RELEASE(req);
    }

    PMIX_WAKEUP_THREAD(&c->lock);
}

/* ------------------------------------------------------------------ *
 * 5. the entry points, reached from a process with no server library
 * ------------------------------------------------------------------ */

/* May or may not be called: what these entry points do for a role with
 * no server library behind them is not a contract, so this exists only
 * to give the request somewhere to land. */
static void tolerant_op(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
}

static int tool_child(int which)
{
    pmix_proc_t myproc, target;
    pmix_info_t tinfo;
    pmix_status_t rc;
    pmix_nspace_t ns;

    PMIX_INFO_LOAD(&tinfo, PMIX_TOOL_DO_NOT_CONNECT, NULL, PMIX_BOOL);
    rc = PMIx_tool_init(&myproc, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != rc) {
        return 3;
    }

    PMIX_LOAD_NSPACE(ns, "regut-child");
    PMIX_LOAD_PROCID(&target, "regut-child", 0);

    if (0 == which) {
        rc = PMIx_server_register_nspace(ns, 1, js_info(1), 1, tolerant_op, NULL);
    } else {
        rc = PMIx_server_register_client(&target, geteuid(), getegid(), NULL,
                                         tolerant_op, NULL);
    }
    /* give the progress thread a turn: the shifted handler is what used
     * to walk the NULL sentinel, and it has not run yet. What the entry
     * point answered a tool is not asserted - it is not a contract. */
    (void) PMIx_Get(&myproc, PMIX_UNIV_SIZE, NULL, 0, NULL);
    PMIx_tool_finalize();
    (void) rc;
    return 0;
}

static void check_tool_refusal(const char *name, int which)
{
    pid_t child;
    int status = 0;

    fflush(stdout);
    child = fork();
    if (0 == child) {
        _exit(tool_child(which));
    }
    if (0 > child) {
        report(name, 0);
        return;
    }
    if (0 > waitpid(child, &status, 0)) {
        report(name, 0);
        return;
    }
    report(name, WIFEXITED(status) && 0 == WEXITSTATUS(status));
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_status_t rc;
    pmix_proc_t pr;
    pmix_nspace_t ns;
    pmix_namespace_t *nptr, *tmp;
    size_t nsbefore, nsafter;
    bool found;

    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "server_registration: namespace/client registration unit tests\n");

    /* the refusal cases fork, so they run before the library is up */
    check_tool_refusal("register_nspace from a tool is not fatal", 0);
    check_tool_refusal("register_client from a tool is not fatal", 1);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* --- argument screens ------------------------------------------- */
    PMIX_LOAD_NSPACE(ns, "");
    rc = PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
    report("register_nspace refuses an empty namespace", PMIX_ERR_BAD_PARAM == rc);

    rc = PMIx_server_register_client(NULL, geteuid(), getegid(), NULL, NULL, NULL);
    report("register_client refuses a NULL proc", PMIX_ERR_BAD_PARAM == rc);

    PMIX_LOAD_PROCID(&pr, "", 0);
    rc = PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
    report("register_client refuses an empty namespace", PMIX_ERR_BAD_PARAM == rc);

    /* --- an empty deregistration must not take a real namespace ------ *
     * Against an unfixed library PMIX_CHECK_NSPACE matches the first
     * namespace on the list and this tears it down. */
    PMIX_LOAD_PROCID(&pr, "regut-bystander", 0);
    PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
    PMIX_LOAD_NSPACE(ns, "regut-bystander");
    PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
    progress_barrier();

    nsbefore = pmix_list_get_size(&pmix_globals.nspaces);

    PMIX_CONSTRUCT_LOCK(&oplock);
    opstatus = PMIX_ERR_NOT_SUPPORTED;
    PMIX_LOAD_NSPACE(ns, "");
    PMIx_server_deregister_nspace(ns, opcbfunc, NULL);
    PMIX_WAIT_THREAD(&oplock);
    PMIX_DESTRUCT_LOCK(&oplock);
    report("deregister_nspace refuses an empty namespace", PMIX_ERR_BAD_PARAM == opstatus);

    progress_barrier();
    nsafter = pmix_list_get_size(&pmix_globals.nspaces);
    found = false;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, "regut-bystander")) {
            found = true;
            break;
        }
    }
    report("no namespace was destroyed by it", nsbefore == nsafter && found);

    /* --- PMIX_REGISTER_NODATA still finishes a pending collective ---- */
    {
        trkbuild_t b;
        pmix_info_t nodata;

        PMIX_LOAD_PROCID(&pr, NODATANS, 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_PROCID(&pr, NODATANS, 1);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        progress_barrier();

        memset(&b, 0, sizeof(b));
        PMIX_CONSTRUCT_LOCK(&b.lock);
        PMIX_THREADSHIFT(&b, build_tracker);
        PMIX_WAIT_THREAD(&b.lock);
        PMIX_DESTRUCT_LOCK(&b.lock);

        report("a tracker parked on the unregistered namespace was built", NULL != b.trk);
        if (NULL != b.trk) {
            report("the parked tracker starts undefined and uncounted",
                   !b.trk->def_complete && 0 == b.trk->nlocal);

            PMIX_INFO_LOAD(&nodata, PMIX_REGISTER_NODATA, NULL, PMIX_BOOL);
            PMIX_LOAD_NSPACE(ns, NODATANS);
            PMIx_server_register_nspace(ns, 2, &nodata, 1, NULL, NULL);
            PMIX_INFO_DESTRUCT(&nodata);
            progress_barrier();

            report("a NODATA registration still defines the tracker",
                   b.trk->def_complete);
            report("a NODATA registration still contributes its local count",
                   2 == b.trk->nlocal);

            PMIX_CONSTRUCT_LOCK(&b.lock);
            PMIX_THREADSHIFT(&b, drop_tracker);
            PMIX_WAIT_THREAD(&b.lock);
            PMIX_DESTRUCT_LOCK(&b.lock);
        }
    }

    /* --- a proc-info array identified by PMIX_PROCID, not first ------ */
    {
        pmix_info_t upd;
        pmix_data_array_t *da;
        pmix_info_t *iptr;
        pmix_proc_t tgt;
        fetchchk_t f;

        PMIX_LOAD_PROCID(&pr, UPDNS, 0);
        PMIx_server_register_client(&pr, geteuid(), getegid(), NULL, NULL, NULL);
        PMIX_LOAD_NSPACE(ns, UPDNS);
        PMIx_server_register_nspace(ns, 1, js_info(1), 1, NULL, NULL);
        progress_barrier();

        /* the identifier is a PMIX_PROCID and it is NOT in slot 0 - both
         * of which the old code got wrong */
        da = PMIx_Data_array_create(2, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], PMIX_HOSTNAME, UPDHOST, PMIX_STRING);
        PMIX_LOAD_PROCID(&tgt, UPDNS, 1);
        PMIX_INFO_LOAD(&iptr[1], PMIX_PROCID, &tgt, PMIX_PROC);

        PMIX_INFO_CONSTRUCT(&upd);
        PMIX_LOAD_KEY(upd.key, PMIX_PROC_INFO_ARRAY);
        upd.value.type = PMIX_DATA_ARRAY;
        upd.value.data.darray = da;

        PMIX_LOAD_NSPACE(ns, UPDNS);
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        report("an update carrying a proc-info array is accepted",
               PMIX_OPERATION_SUCCEEDED == rc || PMIX_SUCCESS == rc);
        PMIX_INFO_DESTRUCT(&upd);
        progress_barrier();

        memset(&f, 0, sizeof(f));
        PMIX_CONSTRUCT_LOCK(&f.lock);
        PMIX_THREADSHIFT(&f, fetch_hostname);
        PMIX_WAIT_THREAD(&f.lock);
        PMIX_DESTRUCT_LOCK(&f.lock);

        report("the array's data landed on the rank the PMIX_PROCID named",
               NULL != f.host && 0 == strcmp(f.host, UPDHOST));
        if (NULL != f.host) {
            free(f.host);
        }
    }

    /* --- a purge must not reap this process's own IOF registration --- */
    {
        iofchk_t c;

        memset(&c, 0, sizeof(c));
        PMIX_CONSTRUCT_LOCK(&c.lock);
        PMIX_THREADSHIFT(&c, check_iof_purge);
        PMIX_WAIT_THREAD(&c.lock);
        PMIX_DESTRUCT_LOCK(&c.lock);

        report("an IOF request with no requestor was recorded", 0 <= c.idx);
        report("purging a departing namespace leaves our own request alone",
               c.survived);
    }

    /* --- a job's user and group given by name --- */
    {
        struct passwd *pw = getpwuid(geteuid());
        struct group *gr = getgrgid(getegid());
        pmix_info_t idinfo[3];
        uint32_t id = 0, jsize = 1;
        bool isnum = false;

        if (NULL != pw && NULL != pw->pw_name && NULL != gr && NULL != gr->gr_name) {
            PMIX_INFO_LOAD(&idinfo[0], PMIX_USERID, pw->pw_name, PMIX_STRING);
            PMIX_INFO_LOAD(&idinfo[1], PMIX_GRPID, gr->gr_name, PMIX_STRING);
            PMIX_INFO_LOAD(&idinfo[2], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
            PMIX_LOAD_NSPACE(ns, IDNS);
            rc = PMIx_server_register_nspace(ns, 1, idinfo, 3, NULL, NULL);
            report("a job whose user and group are given by name registers",
                   PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
            report("the host's array is left as it was",
                   PMIX_STRING == idinfo[0].value.type && PMIX_STRING == idinfo[1].value.type);
            PMIX_INFO_DESTRUCT(&idinfo[0]);
            PMIX_INFO_DESTRUCT(&idinfo[1]);
            PMIX_INFO_DESTRUCT(&idinfo[2]);
            progress_barrier();

            check_stored_id(PMIX_USERID, &id, &isnum);
            report("the job's user is stored as its number", isnum && (uint32_t) geteuid() == id);
            check_stored_id(PMIX_GRPID, &id, &isnum);
            report("the job's group is stored as its number", isnum && (uint32_t) getegid() == id);
        } else {
            fprintf(stdout, "  SKIP: this process's user or group has no name\n");
        }

        PMIX_INFO_LOAD(&idinfo[0], PMIX_GRPID, "regut-no-such-group", PMIX_STRING);
        PMIX_INFO_LOAD(&idinfo[1], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
        PMIX_LOAD_NSPACE(ns, "regut-idname-bad");
        rc = PMIx_server_register_nspace(ns, 1, idinfo, 2, NULL, NULL);
        report("a job whose group name does not resolve is refused", PMIX_ERR_NOT_FOUND == rc);
        PMIX_INFO_DESTRUCT(&idinfo[0]);
        PMIX_INFO_DESTRUCT(&idinfo[1]);
        progress_barrier();
    }

    /* --- a registration carrying job data must give the job's size --- */
    {
        pmix_info_t jinfo[2], upd;
        pmix_data_array_t *da;
        pmix_info_t *iptr;
        uint32_t jsize = 4, val = 7;

        /* no size, no data */
        PMIX_LOAD_NSPACE(ns, JSNS_NONE);
        rc = PMIx_server_register_nspace(ns, 1, NULL, 0, NULL, NULL);
        report("a registration with no job size is refused", PMIX_ERR_BAD_PARAM == rc);
        progress_barrier();
        PMIX_INFO_LOAD(&upd, JSKEY, &val, PMIX_UINT32);
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        report("...and leaves no namespace behind", PMIX_ERR_NOT_FOUND == rc);
        PMIX_INFO_DESTRUCT(&upd);
        progress_barrier();

        /* other job data, no size */
        PMIX_LOAD_NSPACE(ns, JSNS_DATA);
        PMIX_INFO_LOAD(&jinfo[0], JSKEY, &val, PMIX_UINT32);
        rc = PMIx_server_register_nspace(ns, 1, jinfo, 1, NULL, NULL);
        report("a registration with job data but no job size is refused",
               PMIX_ERR_BAD_PARAM == rc);
        PMIX_INFO_DESTRUCT(&jinfo[0]);
        progress_barrier();

        /* the size inside a PMIX_JOB_INFO_ARRAY */
        da = PMIx_Data_array_create(1, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
        PMIX_INFO_CONSTRUCT(&jinfo[0]);
        PMIX_LOAD_KEY(jinfo[0].key, PMIX_JOB_INFO_ARRAY);
        jinfo[0].value.type = PMIX_DATA_ARRAY;
        jinfo[0].value.data.darray = da;
        PMIX_LOAD_NSPACE(ns, JSNS_ARRAY);
        rc = PMIx_server_register_nspace(ns, 1, jinfo, 1, NULL, NULL);
        report("a job size given inside PMIX_JOB_INFO_ARRAY is accepted",
               PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
        PMIX_INFO_DESTRUCT(&jinfo[0]);
        progress_barrier();

        /* a refused registration of a namespace already held leaves it */
        PMIX_LOAD_NSPACE(ns, JSNS_HELD);
        rc = PMIx_server_register_nspace(ns, 1, js_info(4), 1, NULL, NULL);
        report("a registration giving the job size is accepted",
               PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
        progress_barrier();
        rc = PMIx_server_register_nspace(ns, 1, NULL, 0, NULL, NULL);
        report("registering it again with no job size is refused", PMIX_ERR_BAD_PARAM == rc);
        progress_barrier();
        PMIX_INFO_LOAD(&upd, JSKEY, &val, PMIX_UINT32);
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        report("...and the namespace is still registered, taking an update with no size",
               PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
        PMIX_INFO_DESTRUCT(&upd);
        progress_barrier();

        /* PMIX_REGISTER_NODATA, then the job data in an update */
        PMIX_INFO_LOAD(&jinfo[0], PMIX_REGISTER_NODATA, NULL, PMIX_BOOL);
        PMIX_LOAD_NSPACE(ns, JSNS_NODATA);
        rc = PMIx_server_register_nspace(ns, 1, jinfo, 1, NULL, NULL);
        report("a NODATA registration need not give the job size",
               PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
        PMIX_INFO_DESTRUCT(&jinfo[0]);
        progress_barrier();

        da = PMIx_Data_array_create(1, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], JSKEY, &val, PMIX_UINT32);
        PMIX_INFO_CONSTRUCT(&upd);
        PMIX_LOAD_KEY(upd.key, PMIX_JOB_INFO_ARRAY);
        upd.value.type = PMIX_DATA_ARRAY;
        upd.value.data.darray = da;
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        report("the update bringing its job data without the size is refused",
               PMIX_ERR_BAD_PARAM == rc);
        PMIX_INFO_DESTRUCT(&upd);
        progress_barrier();

        da = PMIx_Data_array_create(2, PMIX_INFO);
        iptr = (pmix_info_t *) da->array;
        PMIX_INFO_LOAD(&iptr[0], JSKEY, &val, PMIX_UINT32);
        PMIX_INFO_LOAD(&iptr[1], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
        PMIX_INFO_CONSTRUCT(&upd);
        PMIX_LOAD_KEY(upd.key, PMIX_JOB_INFO_ARRAY);
        upd.value.type = PMIX_DATA_ARRAY;
        upd.value.data.darray = da;
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        report("...and one giving the size is accepted",
               PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
        PMIX_INFO_DESTRUCT(&upd);
        progress_barrier();
    }

    /* --- PMIX_NSPACE_UPDATE --- */
    test_nspace_update_attr();

    /* an ordinary deregistration still works */
    PMIX_CONSTRUCT_LOCK(&oplock);
    opstatus = PMIX_ERR_NOT_SUPPORTED;
    PMIX_LOAD_NSPACE(ns, "regut-bystander");
    PMIx_server_deregister_nspace(ns, opcbfunc, NULL);
    PMIX_WAIT_THREAD(&oplock);
    PMIX_DESTRUCT_LOCK(&oplock);
    progress_barrier();

    nptr = NULL;
    PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(tmp->nspace, "regut-bystander")) {
            nptr = tmp;
            break;
        }
    }
    report("a named deregistration removes that namespace", NULL == nptr);

    PMIx_server_finalize();

    fprintf(stdout, "server_registration: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
