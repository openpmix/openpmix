/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2019 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2018      IBM Corporation.  All rights reserved.
 * Copyright (c) 2018-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 *
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * Copyright (c) 2026      Barcelona Supercomputing Center (BSC-CNS). All Rights Reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "pmix_common.h"
#include "src/include/pmix_globals.h"

#include "src/class/pmix_list.h"
#include "src/mca/pcompress/pcompress.h"
#include "src/mca/preg/preg.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_show_help.h"

#include "src/mca/gds/base/base.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/server/pmix_server_ops.h"
#include "src/client/pmix_client_ops.h"

/* What the marks since the last hash covered: every namespace, or the
 * one named here. A run of writes to one namespace - a reply stored one
 * key at a time - then walks the list once. Before the first hash every
 * namespace is unmarked already, so the stores made during init do not
 * walk the list at all. */
static bool all_marked = true;
static pmix_nspace_t last_marked = {0};

/* Marks made from a thread other than the progress thread: the namespace
 * list, the marks above and the client's hashes are its state, so such a
 * mark only counts itself here. The progress thread acts on the count
 * when it next looks - see pmix_gds_base_job_data_sync() and
 * pmix_gds_base_offthread_marks(). A wait for the progress thread instead
 * would never end under PMIX_EXTERNAL_PROGRESS, where nobody may be
 * running it. */
static pmix_atomic_int32_t offthread_marks = 0;
static uint32_t offthread_seen = 0;

static void mark_job_data(const char *nspace);

static bool is_server(void)
{
    return NULL != pmix_globals.mypeer && PMIX_PEER_IS_SERVER(pmix_globals.mypeer);
}

void pmix_gds_base_job_data_changed(const char *nspace)
{
    if (!pmix_progress_thread_is_current()) {
        (void) atomic_fetch_add_explicit(&offthread_marks, 1, memory_order_release);
        return;
    }
    /* a local write: the copy we hold no longer matches a hash we kept
     * for it as a client */
    if (NULL == nspace) {
        pmix_client_release_job_data_hashes();
    } else {
        pmix_client_forget_job_data_hash(nspace);
    }
    if (is_server()) {
        mark_job_data(nspace);
    }
}

void pmix_gds_base_job_data_received(void)
{
    /* job data that arrived with its own hash, or that made the client
     * drop it: only the hashes we serve are affected */
    if (!is_server()) {
        return;
    }
    if (!pmix_progress_thread_is_current()) {
        (void) atomic_fetch_add_explicit(&offthread_marks, 1, memory_order_release);
        return;
    }
    mark_job_data(NULL);
}

void pmix_gds_base_job_info_stored(const char *nspace)
{
    if (!pmix_progress_thread_is_current()) {
        (void) atomic_fetch_add_explicit(&offthread_marks, 1, memory_order_release);
        return;
    }
    pmix_client_forget_job_data_hash(nspace);
    pmix_gds_base_job_data_received();
}

/* acquire: seeing a count means seeing the write made before it */
uint32_t pmix_gds_base_offthread_marks(void)
{
    return (uint32_t) atomic_load_explicit(&offthread_marks, memory_order_acquire);
}

void pmix_gds_base_job_data_sync(void)
{
    uint32_t now = pmix_gds_base_offthread_marks();

    if (now != offthread_seen) {
        offthread_seen = now;
        mark_job_data(NULL);
    }
}

static void mark_job_data(const char *nspace)
{
    pmix_namespace_t *ns;

    if (all_marked || (NULL != nspace && PMIX_CHECK_NSPACE_STRICT(last_marked, nspace))) {
        return;
    }

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL == nspace) {
            ns->jobdata_hash_valid = false;
        } else if (NULL != ns->nspace && 0 == strcmp(ns->nspace, nspace)) {
            ns->jobdata_hash_valid = false;
            break;
        }
    }
    if (NULL == nspace) {
        all_marked = true;
    } else {
        PMIX_LOAD_NSPACE(last_marked, nspace);
    }
}

static void forget_marks(bool all)
{
    all_marked = all;
    memset(last_marked, 0, sizeof(last_marked));
}

void pmix_gds_base_job_data_hashed(void)
{
    forget_marks(false);
}

void pmix_gds_base_job_data_reset(void)
{
    forget_marks(true);
}

bool pmix_gds_base_session_key(const char *key)
{
    return PMIx_Check_key(key, PMIX_SESSION_INFO_ARRAY) || pmix_check_session_info(key);
}

void pmix_gds_base_kv_stored(const pmix_proc_t *proc, pmix_scope_t scope, const char *key)
{
    /* a client neither serves a hash nor keeps one for its own namespace,
     * which is where every PMIx_Put lands */
    if (NULL == key ||
        (!is_server() && PMIX_CHECK_NSPACE(proc->nspace, pmix_globals.myid.nspace))) {
        return;
    }
    /* gds/hash files these into the session, node and app tables and the
     * job size, whatever the rank and scope (pmix_gds_hash_store). All are
     * reserved keys, so an application key is turned away on the prefix */
    if (PMIx_Check_reserved_key(key)) {
        if (PMIx_Check_key(key, PMIX_SESSION_INFO_ARRAY)) {
            pmix_gds_base_job_data_changed(NULL);
            return;
        }
        if (PMIx_Check_key(key, PMIX_NODE_INFO_ARRAY) ||
            PMIx_Check_key(key, PMIX_APP_INFO_ARRAY) || PMIx_Check_key(key, PMIX_JOB_SIZE)) {
            pmix_gds_base_job_data_changed(proc->nspace);
            return;
        }
    }
    /* What a job-data reply is built from: "internal" (PMIX_INTERNAL, and
     * job-level data under PMIX_RANK_WILDCARD). This process's own puts at
     * other scopes used to be copied there too, and no longer are. */
    if (PMIX_RANK_WILDCARD == proc->rank || PMIX_INTERNAL == scope || PMIX_DEL_INTERNAL == scope ||
        PMIX_DEL_LOCAL == scope || PMIX_DEL_REMOTE == scope || PMIX_DEL_GLOBAL == scope) {
        pmix_gds_base_job_data_changed(pmix_gds_base_session_key(key) ? NULL : proc->nspace);
    }
}

void pmix_gds_base_job_info_changed(const char *nspace, const pmix_info_t info[], size_t ninfo)
{
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (pmix_gds_base_session_key(info[n].key)) {
            nspace = NULL;
            break;
        }
    }
    pmix_gds_base_job_data_changed(nspace);
}

/* carries a fetch across to the progress thread - see
 * pmix_gds_base_fetch_kv_tsafe() below */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_peer_t *peer;
    pmix_cb_t *cb;
    pmix_status_t status;
} pmix_gds_fetch_caddy_t;

static void fetch_shift(int sd, short args, void *cbdata)
{
    pmix_gds_fetch_caddy_t *fc = (pmix_gds_fetch_caddy_t *) cbdata;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(fc);
    PMIX_GDS_FETCH_KV(rc, fc->peer, fc->cb);
    fc->status = rc;
    PMIX_POST_OBJECT(fc);
    PMIX_WAKEUP_THREAD(&fc->lock);
}

/* Which realm answers this request. THE ONLY PLACE THIS IS DECIDED.
 *
 * Two things used to decide it independently: process_request() in
 * src/client/pmix_client_get.c, from the directives it had parsed, and
 * each gds module's fetch, from the key and the three realm
 * qualifiers. They disagreed about PMIX_JOB_INFO - the client honored
 * it by clearing the realm a key had selected, the modules had never
 * heard of it - so a request could look like a plain job-level lookup
 * to the client and be answered from the session realm by the
 * datastore. Two consequences, one of which is a data race: the caller
 * got an answer from a realm it had explicitly steered away from, and
 * on an is_tsafe module the session structures were read from the
 * application's thread, which is the one thread they are not protected
 * against.
 *
 * The precedence, in one place so it cannot be read two ways:
 *
 *   1. A realm qualifier decides it. Later qualifiers override earlier
 *      ones, and a qualifier set FALSE de-selects its realm without
 *      handing the decision back to the key - "not the node realm" is
 *      an answer, not an absence of one.
 *   2. Failing that, the key decides it: a key that names a realm is
 *      answered from that realm even though nothing said so.
 *   3. Failing that, the job's own realm.
 *
 * A NULL key has no realm of its own - it is an aggregate of everything
 * a proc put - and yields PMIX_REALM_JOB, which is where the whole-job
 * walk starts. The callers that care about aggregates test for the NULL
 * key themselves; this answers only "which realm".
 */
PMIX_EXPORT pmix_realm_t pmix_gds_base_request_realm(const char *key,
                                                     const pmix_info_t info[],
                                                     size_t ninfo)
{
    pmix_realm_t realm = PMIX_REALM_UNDEF;
    bool given = false;
    size_t n;

    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_JOB_INFO)) {
            realm = PMIX_REALM_JOB;
            given = true;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_INFO)) {
            realm = PMIX_INFO_TRUE(&info[n]) ? PMIX_REALM_SESSION : PMIX_REALM_JOB;
            given = true;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_NODE_INFO)) {
            realm = PMIX_INFO_TRUE(&info[n]) ? PMIX_REALM_NODE : PMIX_REALM_JOB;
            given = true;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_APP_INFO)) {
            realm = PMIX_INFO_TRUE(&info[n]) ? PMIX_REALM_APP : PMIX_REALM_JOB;
            given = true;
        }
    }
    if (given) {
        return realm;
    }
    if (NULL != key) {
        if (pmix_check_session_info(key)) {
            return PMIX_REALM_SESSION;
        }
        if (pmix_check_node_info(key)) {
            return PMIX_REALM_NODE;
        }
        if (pmix_check_app_info(key)) {
            return PMIX_REALM_APP;
        }
    }
    return PMIX_REALM_JOB;
}

/* May this fetch run on the CALLER'S thread against an is_tsafe module?
 *
 * Only a keyed lookup that stays in the job's own realm. Resolving any
 * other realm is further work - in gds/shmem3 it reaches the session
 * tracker and the process-global sessions list, neither of which is
 * synchronized against the progress thread - and a NULL key is an
 * aggregate across scopes rather than a lookup.
 *
 * The realm is passed in rather than computed: by the time anyone asks
 * this, it has already been worked out once for the fetch.
 */
static bool request_runs_inline(const char *key, pmix_realm_t realm)
{
    return (NULL != key && PMIX_REALM_JOB == realm);
}

pmix_status_t pmix_gds_base_fetch_kv_tsafe(struct pmix_peer_t *peer, pmix_cb_t *cb)
{
    /* on the stack because we wait for it: PMIX_WAIT_THREAD holds this
     * frame until the handler has woken us, which is the one shape in
     * which a caddy may live there (see PMIx_Load_topology for the
     * other) */
    pmix_gds_fetch_caddy_t fc;
    pmix_status_t rc;

    /* Work out the realm once, here, and leave it on the caddy: the
     * fetch macro will not recompute what is already set, and the
     * module is handed the answer rather than deriving its own. */
    if (PMIX_REALM_UNDEF == cb->realm) {
        cb->realm = pmix_gds_base_request_realm(cb->key, cb->info, cb->ninfo);
    }
    PMIX_GDS_FETCH_IS_TSAFE(rc, peer);
    if (PMIX_SUCCESS == rc && request_runs_inline(cb->key, cb->realm)) {
        /* the module may be read from anywhere, and this request stays
         * inside the job realm, where that is true */
        PMIX_GDS_FETCH_KV(rc, peer, cb);
        return rc;
    }
    if (pmix_progress_thread_is_current()) {
        /* already the thread that does every store */
        PMIX_GDS_FETCH_KV(rc, peer, cb);
        return rc;
    }
    if (NULL == pmix_globals.evbase ||
        pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* there is nobody to hand it to, and nobody to race with either -
         * before the thread starts and after it stops, this process is
         * the only one touching the store */
        PMIX_GDS_FETCH_KV(rc, peer, cb);
        return rc;
    }

    PMIX_CONSTRUCT_LOCK(&fc.lock);
    fc.peer = peer;
    fc.cb = cb;
    fc.status = PMIX_ERR_INIT;
    PMIX_THREADSHIFT(&fc, fetch_shift);
    PMIX_WAIT_THREAD(&fc.lock);
    rc = fc.status;
    PMIX_DESTRUCT_LOCK(&fc.lock);
    return rc;
}

char *pmix_gds_base_get_available_modules(void)
{
    if (!pmix_gds_globals.initialized) {
        return NULL;
    }

    return strdup(pmix_gds_globals.all_mods);
}

char *pmix_gds_base_legacy_modules(const char *modules)
{
    /* every datastore a release before v7.0 has */
    static const char *const known[] = {"hash", "ds12", "ds21", NULL};
    char **list, **keep = NULL, *reply;
    int n, k;

    if (NULL == modules) {
        return NULL;
    }
    list = PMIx_Argv_split(modules, ',');
    for (n = 0; NULL != list && NULL != list[n]; n++) {
        for (k = 0; NULL != known[k]; k++) {
            if (0 == strcmp(list[n], known[k])) {
                if (PMIX_SUCCESS != PMIx_Argv_append_nosize(&keep, list[n])) {
                    PMIx_Argv_free(list);
                    PMIx_Argv_free(keep);
                    return NULL;
                }
                break;
            }
        }
    }
    PMIx_Argv_free(list);
    if (NULL == keep) {
        return strdup(modules);
    }
    reply = PMIx_Argv_join(keep, ',');
    PMIx_Argv_free(keep);
    return reply;
}

/* Select a gds module per the given directives */
pmix_gds_base_module_t *pmix_gds_base_assign_module(pmix_info_t *info, size_t ninfo)
{
    return pmix_gds_base_assign_module_for(info, ninfo, true);
}

pmix_gds_base_module_t *pmix_gds_base_assign_module_for(pmix_info_t *info, size_t ninfo,
                                                        bool local_socket)
{
    pmix_gds_base_active_module_t *active;
    pmix_gds_base_module_t *mod = NULL;
    int pri, priority = -1;

    if (!pmix_gds_globals.initialized) {
        return NULL;
    }

    PMIX_LIST_FOREACH (active, &pmix_gds_globals.actives, pmix_gds_base_active_module_t) {
        if (NULL == active->module->assign_module) {
            continue;
        }
        if (active->module->local_only && !local_socket) {
            continue;
        }
        if (PMIX_SUCCESS == active->module->assign_module(info, ninfo, &pri)) {
            if (pri < 0) {
                /* use the default priority from the component */
                pri = active->pri;
            }
            if (priority < pri) {
                mod = active->module;
                priority = pri;
            }
        }
    }

    return mod;
}

pmix_status_t pmix_gds_base_setup_fork(const pmix_proc_t *proc, char ***env)
{
    pmix_gds_base_active_module_t *active;
    pmix_status_t rc;

    if (!pmix_gds_globals.initialized) {
        return PMIX_ERR_INIT;
    }

    PMIX_LIST_FOREACH (active, &pmix_gds_globals.actives, pmix_gds_base_active_module_t) {
        if (NULL == active->module->setup_fork) {
            continue;
        }
        rc = active->module->setup_fork(proc, env);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_AVAILABLE != rc) {
            return rc;
        }
    }

    return PMIX_SUCCESS;
}

/* The ranks of one namespace that are clients of ours and have committed
 * data to us - those with an entry on their modex log - sorted, so the
 * walker below can ask about each blob of a fence result in log time. A
 * result can carry a blob for every rank of a very large job, and the
 * namespace's rank list is a linked list. */
typedef struct {
    pmix_list_item_t super;
    pmix_nspace_t nspace;
    pmix_rank_t *ranks;
    size_t nranks;
} own_ranks_t;
static void orcon(own_ranks_t *p)
{
    memset(p->nspace, 0, sizeof(p->nspace));
    p->ranks = NULL;
    p->nranks = 0;
}
static void ordes(own_ranks_t *p)
{
    free(p->ranks);
}
static PMIX_CLASS_INSTANCE(own_ranks_t, pmix_list_item_t, orcon, ordes);

static int rank_cmp(const void *a, const void *b)
{
    const pmix_rank_t ra = *(const pmix_rank_t *) a;
    const pmix_rank_t rb = *(const pmix_rank_t *) b;
    return (ra < rb) ? -1 : (ra > rb) ? 1 : 0;
}

/* NULL only when the list could not be built - a walker that cannot
 * tell which ranks are ours must not store any of them */
static own_ranks_t *own_ranks_get(pmix_list_t *cache, const char *nspace)
{
    own_ranks_t *o;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_rank_info_t *info;
    size_t n;

    PMIX_LIST_FOREACH (o, cache, own_ranks_t) {
        if (PMIX_CHECK_NSPACE(o->nspace, nspace)) {
            return o;
        }
    }
    o = PMIX_NEW(own_ranks_t);
    if (NULL == o) {
        return NULL;
    }
    PMIX_LOAD_NSPACE(o->nspace, nspace);
    pmix_list_append(cache, &o->super);
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(ns->nspace, nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || 0 == pmix_list_get_size(&nptr->ranks)) {
        return o;
    }
    o->ranks = (pmix_rank_t *) malloc(pmix_list_get_size(&nptr->ranks) * sizeof(pmix_rank_t));
    if (NULL == o->ranks) {
        pmix_list_remove_item(cache, &o->super);
        PMIX_RELEASE(o);
        return NULL;
    }
    n = 0;
    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
        if (0 < info->modex_next_id) {
            o->ranks[n++] = info->pname.rank;
        }
    }
    o->nranks = n;
    qsort(o->ranks, o->nranks, sizeof(pmix_rank_t), rank_cmp);
    return o;
}

/* is the blob's rank one of ours? PMIX_ERR_NOMEM if that cannot be told */
static pmix_status_t own_rank(pmix_list_t *cache, const pmix_proc_t *proc, bool *own)
{
    own_ranks_t *o;

    *own = false;
    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        return PMIX_SUCCESS;
    }
    o = own_ranks_get(cache, proc->nspace);
    if (NULL == o) {
        return PMIX_ERR_NOMEM;
    }
    if (0 < o->nranks) {
        *own = (NULL != bsearch(&proc->rank, o->ranks, o->nranks, sizeof(pmix_rank_t),
                                rank_cmp));
    }
    return PMIX_SUCCESS;
}

/* A plain key, or NULL for a qualified value (PMIX_QUALIFIED_VALUE, the
 * key a fetch returns one under) or a kval with no key. A complete blob
 * concerns plain keys only: the log never sends a tombstone for a
 * qualified value, and values held under qualifiers - a group's
 * construct data, say - did not come from the process's commits. */
static const char *plain_key(const pmix_kval_t *kv)
{
    if (NULL == kv->key || PMIx_Check_key(kv->key, PMIX_QUALIFIED_VALUE)) {
        return NULL;
    }
    return kv->key;
}

pmix_status_t pmix_gds_base_modex_stale(pmix_buffer_t *pbkt, pmix_list_t *held,
                                        char ***stale)
{
    pmix_hash_table_t carried;
    pmix_kval_t kv, *hk;
    pmix_key_t kbuf;
    const char *id;
    char *start;
    void *ptr;
    int32_t cnt;
    pmix_status_t rc;
    size_t nstale = 0, nheld;

    *stale = NULL;
    if (NULL == held || 0 == (nheld = pmix_list_get_size(held))) {
        return PMIX_SUCCESS;
    }
    PMIX_CONSTRUCT(&carried, pmix_hash_table_t);
    rc = pmix_hash_table_init(&carried, 32);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&carried);
        return rc;
    }
    /* what the blob carries - read through a copy of the read position */
    start = pbkt->unpack_ptr;
    PMIX_CONSTRUCT(&kv, pmix_kval_t);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, pbkt, &kv, &cnt, PMIX_KVAL);
    while (PMIX_SUCCESS == rc) {
        id = plain_key(&kv);
        if (NULL != id) {
            PMIX_LOAD_KEY(kbuf, id);
            rc = pmix_hash_table_set_value_ptr(&carried, kbuf, strlen(kbuf) + 1, (void *) 1);
        }
        PMIX_DESTRUCT(&kv);
        PMIX_CONSTRUCT(&kv, pmix_kval_t);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, pbkt, &kv, &cnt, PMIX_KVAL);
    }
    PMIX_DESTRUCT(&kv);
    pbkt->unpack_ptr = start;
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_DESTRUCT(&carried);
        return (PMIX_SUCCESS == rc) ? PMIX_ERR_UNPACK_FAILURE : rc;
    }
    /* sized once for the most there can be; a key is entered in
     * "carried" as it is taken, so a key held twice is taken once */
    *stale = (char **) calloc(nheld + 1, sizeof(char *));
    if (NULL == *stale) {
        PMIX_DESTRUCT(&carried);
        return PMIX_ERR_NOMEM;
    }
    rc = PMIX_SUCCESS;
    PMIX_LIST_FOREACH (hk, held, pmix_kval_t) {
        if (NULL != hk->value && PMIX_UNDEF == hk->value->type) {
            continue;
        }
        id = plain_key(hk);
        if (NULL == id) {
            continue;
        }
        PMIX_LOAD_KEY(kbuf, id);
        if (PMIX_SUCCESS == pmix_hash_table_get_value_ptr(&carried, kbuf, strlen(kbuf) + 1, &ptr)) {
            continue;
        }
        (*stale)[nstale] = strdup(kbuf);
        if (NULL == (*stale)[nstale]) {
            rc = PMIX_ERR_NOMEM;
            break;
        }
        ++nstale;
        rc = pmix_hash_table_set_value_ptr(&carried, kbuf, strlen(kbuf) + 1, (void *) 1);
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    PMIX_DESTRUCT(&carried);
    if (PMIX_SUCCESS != rc || 0 == nstale) {
        PMIx_Argv_free(*stale);
        *stale = NULL;
    }
    return rc;
}

pmix_status_t pmix_gds_base_store_modex(pmix_buffer_t *buff,
                                        const char *nspace,
                                        pmix_gds_base_store_modex_cb_fn_t cb_fn,
                                        void *cbdata)
{
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_buffer_t bkt, bkt3;
    pmix_byte_object_t bo, bo3, bo4, wbo;
    int32_t cnt = 1;
    pmix_server_trkr_t *trk = (pmix_server_trkr_t *) cbdata;
    pmix_proc_t proc;
    pmix_buffer_t pbkt;
    bool compressed, decompressed, found;
    pmix_collect_t last_blob_info_byte, blob_info;
    /* PMIX_BYTE writes exactly one byte through this pointer, and
     * pmix_collect_t is an enum carrying a negative member - so the
     * compiler makes it int-sized and an unpack into it leaves three
     * bytes of the comparisons below reading whatever was on the stack.
     * pmix_server_collect_data packs a uint8_t; read one back. */
    uint8_t blob_info_byte, blob_flags;
    bool own;
    pmix_list_t nspaces, owncache;
    pmix_proclist_t *plist;

    PMIX_CONSTRUCT(&nspaces, pmix_list_t);
    PMIX_CONSTRUCT(&owncache, pmix_list_t);
    last_blob_info_byte = PMIX_COLLECT_INVALID;
    PMIX_CONSTRUCT(&bkt, pmix_buffer_t);
    /* the keys each process's part removes are sent to our local clients
     * as one notice per process, not one per key */
    pmix_server_deleted_begin();

    /* Loop over the enclosed byte object envelopes and
     * store them in our GDS module. There is a byte object
     * from each server involved in the operation. */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, buff, &bo, &cnt, PMIX_BYTE_OBJECT);
    /* If the collect flag is set, we should have some data for unpacking */
    if ((PMIX_COLLECT_YES == trk->collect_type) &&
        (PMIX_SUCCESS != rc)) {
       goto exit;
    }

    while (PMIX_SUCCESS == rc) {
        // setup to unpack the server-level blob
        PMIX_LOAD_BUFFER(pmix_globals.mypeer, &bkt, bo.bytes, bo.size);

        while (PMIX_SUCCESS == rc) {

            // each server contribution contains a compression flag followed by
            // a series of rank-level byte objects

            // first element is a bool indicating if the collection of rank-level
            // objects was compressed
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &bkt, &compressed, &cnt, PMIX_BOOL);
            if (PMIX_SUCCESS != rc) {
                if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
                    // just indicates we reached the end, so silently break
                    break;
                }
                PMIX_ERROR_LOG(rc);
                goto exit;
            }

            // unpack the byte object containing all the rank-level objects
            // provided by this server
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &bkt, &bo3, &cnt, PMIX_BYTE_OBJECT);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto exit;
            }

            // decompress it if required
            if (compressed) {
                decompressed = pmix_compress.decompress((uint8_t**)&wbo.bytes, &wbo.size,
                                                        (uint8_t*)bo3.bytes, bo3.size);
                if (decompressed) {
                    PMIX_BYTE_OBJECT_DESTRUCT(&bo3);
                    bo3.bytes = wbo.bytes;
                    bo3.size = wbo.size;
                } else {
                    /* The sender said these bytes are compressed. If we
                     * cannot expand them we have no data, not the
                     * original bytes - carrying on would hand the
                     * compressed stream to the unpacker and report
                     * whatever it made of it. */
                    PMIX_ERROR_LOG(PMIX_ERR_UNPACK_FAILURE);
                    PMIX_BYTE_OBJECT_DESTRUCT(&bo3);
                    rc = PMIX_ERR_UNPACK_FAILURE;
                    goto exit;
                }
            }

            // set it up for unpacking
            PMIX_CONSTRUCT(&bkt3, pmix_buffer_t);
            PMIX_LOAD_BUFFER(pmix_globals.mypeer, &bkt3, bo3.bytes, bo3.size);

            // unpack the flag indicating if data was collected on that node
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &bkt3, &blob_info_byte, &cnt, PMIX_BYTE);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&bkt3);
                goto exit;
            }
            blob_info = (pmix_collect_t) blob_info_byte;
            /* Screen the value before comparing it. The check below
             * only asks whether the servers agree with each other, so a
             * marker they all agree on and none of us can act on would
             * otherwise pass straight through, and its data would be
             * stored as though it were an ordinary contribution. */
            if (PMIX_COLLECT_NO != blob_info && PMIX_COLLECT_YES != blob_info) {
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_DESTRUCT(&bkt3);
                goto exit;
            }
            /* The servers must agree on the collection strategy -
             * collect vs non-collect is a job-wide directive, which is
             * what the "collection-mismatch" help topic describes. How
             * much each server had to send is its own business and is
             * not stated on the wire. */
            if (PMIX_COLLECT_INVALID == last_blob_info_byte) {
                last_blob_info_byte = blob_info;
            } else if (last_blob_info_byte != blob_info) {
                // we have a mismatch - report the error
                pmix_show_help("help-pmix-server.txt", "collection-mismatch", true);
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_DESTRUCT(&bkt3);
                goto exit;
            }

           /* unpack the enclosed blobs from the various peers */
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &bkt3, &bo4, &cnt, PMIX_BYTE_OBJECT);
            while (PMIX_SUCCESS == rc) {
                /* unpack all the kval's from this peer and store them in
                 * our GDS. Note that PMIx by design holds all data at
                 * the server level until requested. If our GDS is a
                 * shared memory region, then the data may be available
                 * right away - but the client still has to be notified
                 * of its presence. */

                /* setup the byte object for unpacking */
                PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
                PMIX_LOAD_BUFFER(pmix_globals.mypeer, &pbkt, bo4.bytes, bo4.size);

                // unpack the proc that provided this data
                cnt = 1;
                PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &pbkt, &proc, &cnt, PMIX_PROC);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&pbkt);
                    break;
                }
                // and how to read its data - see PMIX_GDS_MODEX_COMPLETE
                cnt = 1;
                PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &pbkt, &blob_flags, &cnt, PMIX_UINT8);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&pbkt);
                    break;
                }
                if (0 != (blob_flags & ~PMIX_GDS_MODEX_COMPLETE)) {
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    rc = PMIX_ERR_BAD_PARAM;
                    PMIX_DESTRUCT(&pbkt);
                    break;
                }

                /* the caller may have asked for only one nspace's data -
                 * local clients of different nspaces can be on different
                 * gds modules, so the same payload gets walked once for
                 * each of them, each time storing only its own share */
                if (NULL != nspace && !PMIX_CHECK_NSPACE(nspace, proc.nspace)) {
                    PMIX_DESTRUCT(&pbkt);
                    /* get the next peer-level blob */
                    cnt = 1;
                    PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &bkt3, &bo4, &cnt,
                                       PMIX_BYTE_OBJECT);
                    continue;
                }

                // track the nspace involved
                found = false;
                PMIX_LIST_FOREACH(plist, &nspaces, pmix_proclist_t) {
                    if (PMIX_CHECK_NSPACE(plist->proc.nspace, proc.nspace)) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    plist = PMIX_NEW(pmix_proclist_t);
                    PMIX_LOAD_NSPACE(plist->proc.nspace, proc.nspace);
                    pmix_list_append(&nspaces, &plist->super);
                }

                /* a complete blob replaces what is held for one process,
                 * so it has to name one */
                if (0 != (blob_flags & PMIX_GDS_MODEX_COMPLETE) &&
                    !PMIX_RANK_IS_VALID(proc.rank)) {
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    rc = PMIX_ERR_BAD_PARAM;
                    PMIX_DESTRUCT(&pbkt);
                    break;
                }
                rc = own_rank(&owncache, &proc, &own);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&pbkt);
                    break;
                }
                if (own) {
                    blob_flags |= PMIX_GDS_MODEX_OWN;
                }
                // call the specific GDS component-provided function to store it
                rc = cb_fn(&proc, &pbkt, blob_info_byte, blob_flags);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_DESTRUCT(&pbkt);
                    break;
                }
                PMIX_DESTRUCT(&pbkt);
                /* get the next peer-level blob */
                cnt = 1;
                PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, &bkt3, &bo4, &cnt, PMIX_BYTE_OBJECT);
            }
            PMIX_DESTRUCT(&bkt3);

            if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
                rc = PMIX_SUCCESS;
            } else if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto exit;
            }
            // prep for next cycle
            PMIX_DESTRUCT(&bkt);
            PMIX_CONSTRUCT(&bkt, pmix_buffer_t);

            /* unpack and process the next server-level blob */
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, pmix_globals.mypeer, buff, &bo, &cnt, PMIX_BYTE_OBJECT);
            if (PMIX_SUCCESS == rc) {
                PMIX_LOAD_BUFFER(pmix_globals.mypeer, &bkt, bo.bytes, bo.size);
            }
        }
    }

    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        rc = PMIX_SUCCESS;
    } else if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    // indicate that we are done processing the modex - need to alert
    // for each nspace involved
    PMIX_LIST_FOREACH(plist, &nspaces, pmix_proclist_t) {
        rc = cb_fn(&plist->proc, NULL, (uint8_t) last_blob_info_byte, 0);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    }

exit:
    pmix_server_deleted_end();
    PMIX_DESTRUCT(&bkt);
    PMIX_LIST_DESTRUCT(&nspaces);
    PMIX_LIST_DESTRUCT(&owncache);
    return rc;
}

pmix_status_t pmix_gds_base_proc_array_id(const pmix_info_t *array, size_t size,
                                          pmix_rank_t *rank, size_t *idpos)
{
    size_t n;
    bool haveproc = false;
    size_t procpos = 0;

    if (NULL == array || 0 == size || NULL == rank || NULL == idpos) {
        return PMIX_ERR_BAD_PARAM;
    }

    for (n = 0; n < size; n++) {
        /* an explicit rank is the preferred identifier, so take it
         * as soon as we see one no matter where it sits */
        if (PMIX_CHECK_KEY(&array[n], PMIX_RANK)) {
            if (PMIX_PROC_RANK != array[n].value.type) {
                return PMIX_ERR_TYPE_MISMATCH;
            }
            *rank = array[n].value.data.rank;
            *idpos = n;
            return PMIX_SUCCESS;
        }
        /* remember the first procid in case no rank turns up */
        if (!haveproc && PMIX_CHECK_KEY(&array[n], PMIX_PROCID)) {
            if (PMIX_PROC != array[n].value.type ||
                NULL == array[n].value.data.proc) {
                return PMIX_ERR_TYPE_MISMATCH;
            }
            haveproc = true;
            procpos = n;
        }
    }

    if (haveproc) {
        *rank = array[procpos].value.data.proc->rank;
        *idpos = procpos;
        return PMIX_SUCCESS;
    }

    /* the array does not say who it describes */
    return PMIX_ERR_TYPE_MISMATCH;
}

pmix_status_t pmix_gds_base_wrap_session_info(uint32_t sessionID,
                                              pmix_info_t info[], size_t ninfo,
                                              pmix_value_t *val)
{
    pmix_data_array_t *array = NULL;
    pmix_info_t *iptr;

    val->type = PMIX_DATA_ARRAY;
    val->data.darray = NULL;

    PMIX_DATA_ARRAY_CREATE(array, ninfo + 1, PMIX_INFO);
    if (NULL == array || NULL == array->array) {
        if (NULL != array) {
            free(array);
        }
        return PMIX_ERR_NOMEM;
    }
    iptr = (pmix_info_t *) array->array;
    /* the session id has to lead: it is what every consumer of this
     * shape reads element zero for */
    PMIX_INFO_LOAD(&iptr[0], PMIX_SESSION_ID, &sessionID, PMIX_UINT32);
    if (0 < ninfo && NULL != info) {
        memcpy(&iptr[1], info, ninfo * sizeof(pmix_info_t));
    }
    val->data.darray = array;
    return PMIX_SUCCESS;
}

void pmix_gds_base_release_session_info(pmix_value_t *val)
{
    pmix_data_array_t *array = val->data.darray;
    pmix_info_t *iptr;

    if (NULL == array) {
        return;
    }
    iptr = (pmix_info_t *) array->array;
    if (NULL != iptr) {
        /* Element zero is the only one we built. Everything past it is a
         * shallow copy of the caller's array, so destructing it here
         * would free values the caller still owns. */
        PMIX_INFO_DESTRUCT(&iptr[0]);
        free(iptr);
    }
    free(array);
    val->data.darray = NULL;
}

/* A node or proc map may reach us in any of three forms: a PMIX_REGEX
 * byte object, a PMIX_REGEX2 (which has to be decoded first), or a plain
 * PMIX_STRING. Decode whichever we were given and hand the raw regex to
 * the caller-supplied preg parser. Keeping this in one place means the
 * top-level keys and the same keys nested inside a PMIX_JOB_INFO_ARRAY
 * accept exactly the same forms - they used not to. */
static pmix_status_t parse_map(const pmix_value_t *val,
                               pmix_status_t (*parser)(const char *, char ***),
                               char ***result)
{
    pmix_status_t rc;
    char *decoded = NULL;

    switch (val->type) {
    case PMIX_REGEX:
        if (NULL == val->data.bo.bytes) {
            return PMIX_ERR_BAD_PARAM;
        }
        return parser(val->data.bo.bytes, result);
    case PMIX_REGEX2:
        if (NULL == val->data.regex2) {
            return PMIX_ERR_BAD_PARAM;
        }
        rc = pmix_preg.parse_regex(val->data.regex2, NULL, 0, &decoded);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        rc = parser(decoded, result);
        free(decoded);
        return rc;
    case PMIX_STRING:
        if (NULL == val->data.string) {
            return PMIX_ERR_BAD_PARAM;
        }
        return parser(val->data.string, result);
    default:
        return PMIX_ERR_TYPE_MISMATCH;
    }
}

pmix_status_t pmix_gds_base_parse_nodemap(const pmix_value_t *val, char ***result)
{
    return parse_map(val, pmix_preg.parse_nodes, result);
}

pmix_status_t pmix_gds_base_parse_procmap(const pmix_value_t *val, char ***result)
{
    return parse_map(val, pmix_preg.parse_procs, result);
}

pmix_status_t pmix_gds_base_node_identity(const char *key, const char *hostname,
                                          uint32_t nodeid, pmix_list_t *kvs)
{
    pmix_kval_t *kv;
    pmix_status_t rc;

    if (NULL == key) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (PMIx_Check_key(key, PMIX_HOSTNAME)) {
        if (NULL == hostname) {
            return PMIX_ERR_NOT_FOUND;
        }
    } else if (PMIx_Check_key(key, PMIX_NODEID)) {
        if (UINT32_MAX == nodeid) {
            return PMIX_ERR_NOT_FOUND;
        }
    } else {
        return PMIX_ERR_NOT_FOUND;
    }

    kv = PMIX_NEW(pmix_kval_t);
    if (NULL == kv) {
        return PMIX_ERR_NOMEM;
    }
    kv->key = strdup(key);
    PMIX_VALUE_CREATE(kv->value, 1);
    if (NULL == kv->key || NULL == kv->value) {
        PMIX_RELEASE(kv);
        return PMIX_ERR_NOMEM;
    }
    if (PMIx_Check_key(key, PMIX_HOSTNAME)) {
        rc = PMIx_Value_load(kv->value, hostname, PMIX_STRING);
    } else {
        rc = PMIx_Value_load(kv->value, &nodeid, PMIX_UINT32);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(kv);
        return rc;
    }
    pmix_list_append(kvs, &kv->super);
    return PMIX_SUCCESS;
}

/* Is "kv" one of the first "n" entries of "kvs"? A plain value is named
 * by its key and a qualified one, which carries its key and qualifiers
 * inside its value, is compared whole. With "by_value", a plain value
 * must have the same value as well: see pmix_gds_base_fetch_committed(). */
static bool committed_dup(pmix_list_t *kvs, size_t n, const pmix_kval_t *kv, bool by_value)
{
    pmix_kval_t *have;
    size_t m = 0;

    PMIX_LIST_FOREACH (have, kvs, pmix_kval_t) {
        if (m++ >= n) {
            break;
        }
        if (!PMIx_Check_key(have->key, kv->key)) {
            continue;
        }
        if (!by_value && !PMIx_Check_key(kv->key, PMIX_QUALIFIED_VALUE)) {
            return true;
        }
        if (NULL != have->value && NULL != kv->value &&
            PMIX_EQUAL == PMIx_Value_compare(have->value, kv->value)) {
            return true;
        }
    }
    return false;
}

static void committed_drain(pmix_cb_t *cb)
{
    pmix_kval_t *kv;

    while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&cb->kvs))) {
        PMIX_RELEASE(kv);
    }
}

/* One read of our own store and then of "theirs", merged. */
static pmix_status_t committed_read(pmix_gds_base_module_t *theirs, pmix_cb_t *cb, bool by_value)
{
    pmix_kval_t *kv;
    pmix_list_t more;
    pmix_status_t rc, rc2;
    size_t ours;

    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, cb);
    if (PMIX_ERR_NOMEM == rc || (PMIX_SUCCESS == rc && NULL != cb->key && !by_value)) {
        return rc;
    }
    if (PMIX_SUCCESS != rc) {
        /* a failed fetch may still have appended something */
        committed_drain(cb);
    }
    ours = pmix_list_get_size(&cb->kvs);
    PMIX_CONSTRUCT(&more, pmix_list_t);
    /* the realm was worked out by the fetch above */
    rc2 = theirs->fetch((struct pmix_peer_t *) pmix_globals.mypeer, cb->proc, cb->scope,
                        cb->copy, cb->key, cb->info, cb->ninfo, cb->realm, cb->get_visibility,
                        cb->scope_exact, &more);
    if (PMIX_SUCCESS == rc2) {
        while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&more))) {
            if (committed_dup(&cb->kvs, ours, kv, by_value)) {
                PMIX_RELEASE(kv);
            } else {
                pmix_list_append(&cb->kvs, &kv->super);
            }
        }
        rc = PMIX_SUCCESS;
    } else if (PMIX_ERR_NOMEM == rc2) {
        rc = rc2;
    } else if (PMIX_SUCCESS != rc && PMIX_ERR_EXISTS_OUTSIDE_SCOPE == rc2) {
        rc = rc2;
    }
    PMIX_LIST_DESTRUCT(&more);
    return rc;
}

bool pmix_gds_base_reads_committed(void)
{
    pmix_peer_t *srv = pmix_client_globals.myserver;

    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        return false;
    }
    /* A launcher is a tool as well; connected to a server of its own, it
     * reads that one's store the same way unless the two differ */
    return (NULL == srv || srv == pmix_globals.mypeer || NULL == srv->nptr ||
            srv->nptr->compat.gds == pmix_globals.mypeer->nptr->compat.gds);
}

pmix_status_t pmix_gds_base_fetch_committed(struct pmix_namespace_t *ns, pmix_cb_t *cb)
{
    pmix_namespace_t *nptr = (pmix_namespace_t *) ns;
    pmix_gds_base_module_t *theirs;
    const pmix_scope_t asked = cb->scope;
    pmix_status_t rc;
    bool every;

    if (NULL == nptr && NULL != cb->proc) {
        pmix_namespace_t *tmp;
        PMIX_LIST_FOREACH (tmp, &pmix_globals.nspaces, pmix_namespace_t) {
            if (PMIX_CHECK_NSPACE_STRICT(tmp->nspace, cb->proc->nspace)) {
                nptr = tmp;
                break;
            }
        }
    }
    theirs = (NULL == nptr) ? NULL : nptr->compat.gds;
    if (NULL == theirs || NULL == theirs->fetch ||
        theirs == pmix_globals.mypeer->nptr->compat.gds) {
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, cb);
        return rc;
    }

    /* A read that applies no visibility rule - the host's own - sees a
     * key the process put at both PMIX_LOCAL and PMIX_REMOTE as our store
     * would have shown it before a fence moved the PMIX_LOCAL value into
     * the other module. Our store alone would now answer with the
     * PMIX_REMOTE copy, the only one it still holds. So a keyed read with
     * no scope asks both stores for the PMIX_LOCAL view first, then the
     * PMIX_REMOTE view, as gds/hash orders its tables; a reserved key is
     * the host's and is read as asked. */
    if (NULL != cb->key && !cb->get_visibility && PMIX_SCOPE_UNDEF == asked &&
        !cb->scope_exact && NULL != cb->proc && PMIX_RANK_IS_VALID(cb->proc->rank) &&
        !PMIX_CHECK_RESERVED_KEY(cb->key)) {
        const pmix_scope_t views[2] = {PMIX_LOCAL, PMIX_REMOTE};

        for (size_t v = 0; v < 2; v++) {
            cb->scope = views[v];
            rc = committed_read(theirs, cb, false);
            if (PMIX_SUCCESS == rc || PMIX_ERR_NOMEM == rc) {
                cb->scope = asked;
                return rc;
            }
            committed_drain(cb);
        }
        cb->scope = asked;
    }

    /* A read for everything - a NULL key, or PMIX_GLOBAL, which collects
     * every copy - returns each copy of a key once, as gds/hash does: the
     * two stores share the job's data, which is kept once, but a key put
     * at two scopes is two copies, now one in each store. With the
     * visibility rule only one of them is ever visible. */
    every = !cb->get_visibility && (NULL == cb->key || PMIX_GLOBAL == asked);
    return committed_read(theirs, cb, every);
}
