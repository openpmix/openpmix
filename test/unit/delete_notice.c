/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Who a server tells that a key was deleted, and how many messages it
 * takes - pmix_server_notify_deleted().
 *
 * The clients are stand-in peers on socketpairs, in the server's client
 * array, so what is checked is what the server actually sent each one,
 * read back off the far end. Each client's job is registered with an
 * owner, and one job grants another job's user access. The cases:
 *
 *   a deletion in a job                    -> sent to the job's own
 *                                             clients and to a client of
 *                                             a user the job grants
 *                                             access; not to a client of
 *                                             a user it does not, nor to
 *                                             the one that asked for it
 *   three deletions gathered between
 *   begin and end                          -> one notice to each peer,
 *                                             listing all three with
 *                                             their scopes
 *   gathered deletions of two processes    -> one notice per process
 *   a client's commit of three deletes      -> one notice to each peer
 *                                             of all three, none to the
 *                                             committer
 *   gathered keys past 1 MiB of names      -> more than one notice, each
 *                                             under the bound, all keys
 *                                             delivered
 *   a deletion in a job held only as a
 *   copy (not registered by the host)      -> sent only to the identities
 *                                             its holder approved
 *   a deletion in a job this server holds
 *   no namespace for                       -> sent to everyone
 *
 * The receiving end - a client acting on the notice - is covered by
 * test/unit/tool_delete.c and test/unit/iof_sender.c.
 */

#include "src/include/pmix_config.h"

#include <arpa/inet.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"

#define NS_A "dn-a" /* grants NS_C's user access */
#define NS_B "dn-b"
#define NS_C "dn-c"

static int failures = 0;
static pmix_server_module_t mymodule = {0};

static void report(const char *what, bool pass)
{
    printf("%-66s : %s\n", what, pass ? "PASS" : "FAIL");
    fflush(stdout);
    if (!pass) {
        ++failures;
    }
}

/* ------------------------------------------------------------------ */
/* running things on the progress thread                               */
/* ------------------------------------------------------------------ */

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    void (*fn)(void *arg);
    void *arg;
} shift_t;
static PMIX_CLASS_INSTANCE(shift_t, pmix_object_t, NULL, NULL);

static void shift_hdlr(int sd, short args, void *cbdata)
{
    shift_t *s = (shift_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    s->fn(s->arg);
    PMIX_WAKEUP_THREAD(&s->lock);
}

static void on_progress_thread(void (*fn)(void *arg), void *arg)
{
    shift_t *s = PMIX_NEW(shift_t);

    PMIX_CONSTRUCT_LOCK(&s->lock);
    s->fn = fn;
    s->arg = arg;
    PMIX_THREADSHIFT(s, shift_hdlr);
    PMIX_WAIT_THREAD(&s->lock);
    PMIX_DESTRUCT_LOCK(&s->lock);
    PMIX_RELEASE(s);
}

/* ------------------------------------------------------------------ */
/* the jobs and their stand-in clients                                 */
/* ------------------------------------------------------------------ */

static uid_t uid_of(int n)
{
    /* neither root nor the server's own user, both of whom may access
     * every job */
    return (uid_t) (geteuid() + 1000 + n);
}

static pmix_status_t register_job(const char *name, uid_t owner, const uid_t *grant)
{
    pmix_info_t info[3], perm;
    pmix_data_array_t *da;
    pmix_nspace_t ns;
    uint32_t uid = (uint32_t) owner, jsize = 2, guid;
    size_t ninfo = 2;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[0], PMIX_USERID, &uid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
    if (NULL != grant) {
        guid = (uint32_t) *grant;
        PMIX_DATA_ARRAY_CREATE(da, 1, PMIX_UINT32);
        memcpy(da->array, &guid, sizeof(uint32_t));
        PMIX_INFO_LOAD(&perm, PMIX_ACCESS_USERIDS, da, PMIX_DATA_ARRAY);
        PMIx_Data_array_free(da);
        PMIX_DATA_ARRAY_CREATE(da, 1, PMIX_INFO);
        memcpy(da->array, &perm, sizeof(pmix_info_t));
        PMIX_INFO_LOAD(&info[2], PMIX_ACCESS_PERMISSIONS, da, PMIX_DATA_ARRAY);
        /* info[2] holds a copy; perm is destructed below, so the
         * array's view of it must not be */
        free(da->array);
        da->array = NULL;
        PMIx_Data_array_free(da);
        PMIX_INFO_DESTRUCT(&perm);
        ninfo = 3;
    }
    PMIX_LOAD_NSPACE(ns, name);
    rc = PMIx_server_register_nspace(ns, 2, info, ninfo, NULL, NULL);
    for (size_t n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return (PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc;
}

typedef struct {
    const char *nspace;
    pmix_rank_t rank;
    uid_t uid;
    pmix_peer_t *peer;
    int far; /* the end we read what the server sent from */
    int index;
} client_t;

static void make_client(void *arg)
{
    client_t *c = (client_t *) arg;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_peer_t *peer;
    int sv[2];

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, c->nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || 0 != socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
        return;
    }
    peer = PMIX_NEW(pmix_peer_t);
    PMIX_RETAIN(nptr);
    peer->nptr = nptr;
    nptr->compat.type = pmix_globals.mypeer->nptr->compat.type;
    nptr->compat.bfrops = pmix_globals.mypeer->nptr->compat.bfrops;
    /* the datastore a connection would have assigned - our own, "hash" */
    if (NULL == nptr->compat.gds) {
        nptr->compat.gds = pmix_globals.mypeer->nptr->compat.gds;
    }
    peer->info = PMIX_NEW(pmix_rank_info_t);
    peer->info->pname.nspace = strdup(c->nspace);
    peer->info->pname.rank = c->rank;
    peer->info->uid = c->uid;
    peer->info->gid = (gid_t) c->uid;
    peer->proc_type.type = PMIX_PROC_CLIENT;
    PMIX_SET_PEER_VERSION(peer, "7.0.0", 2, 0);
    peer->sd = sv[0];
    pmix_ptl_base_set_nonblocking(peer->sd);
    pmix_event_assign(&peer->send_event, pmix_globals.evbase, peer->sd, EV_WRITE | EV_PERSIST,
                      pmix_ptl_base_send_handler, peer);
    c->index = pmix_pointer_array_add(&pmix_server_globals.clients, peer);
    PMIX_RETAIN(peer);
    c->peer = peer;
    c->far = sv[1];
}

static void drop_client(void *arg)
{
    client_t *c = (client_t *) arg;

    if (NULL == c->peer) {
        return;
    }
    pmix_pointer_array_set_item(&pmix_server_globals.clients, c->index, NULL);
    PMIX_RELEASE(c->peer); // the array's reference
    PMIX_RELEASE(c->peer); // ours
    c->peer = NULL;
}

/* ------------------------------------------------------------------ */
/* what the server sends                                               */
/* ------------------------------------------------------------------ */

/* more than any notice here carries */
#define MAXKEYS 100000

typedef struct {
    bool ok;
    pmix_proc_t proc;
    size_t nkeys;
    pmix_scope_t *scopes;
    char **keys;
} notice_t;

static bool read_all(int fd, char *ptr, size_t len)
{
    size_t got = 0;
    ssize_t rc;

    while (got < len) {
        rc = read(fd, ptr + got, len - got);
        if (0 >= rc) {
            return false;
        }
        got += (size_t) rc;
    }
    return true;
}

/* whether a message arrives within msec */
static bool arrives(client_t *c, int msec)
{
    struct pollfd pfd = {.fd = c->far, .events = POLLIN};

    return 1 == poll(&pfd, 1, msec);
}

/* Read one notice off the far end and unpack it the way the client's
 * receive handler does */
static void read_notice(client_t *c, notice_t *m)
{
    pmix_ptl_hdr_t hdr;
    pmix_buffer_t buf;
    pmix_status_t rc;
    int32_t cnt;
    size_t nbytes, k;
    char *payload;

    memset(m, 0, sizeof(*m));
    if (!arrives(c, 5000) || !read_all(c->far, (char *) &hdr, sizeof(hdr)) ||
        PMIX_PTL_TAG_DATA_DELETE != ntohl(hdr.tag)) {
        return;
    }
    nbytes = ntohl(hdr.nbytes);
    payload = (char *) malloc(nbytes);
    if (NULL == payload || !read_all(c->far, payload, nbytes)) {
        free(payload);
        return;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LOAD_BUFFER(c->peer, &buf, payload, nbytes);
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, c->peer, &buf, &m->proc, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS == rc) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, c->peer, &buf, &m->nkeys, &cnt, PMIX_SIZE);
    }
    if (PMIX_SUCCESS == rc && (0 == m->nkeys || MAXKEYS < m->nkeys)) {
        rc = PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_SUCCESS == rc) {
        m->scopes = (pmix_scope_t *) calloc(m->nkeys, sizeof(pmix_scope_t));
        m->keys = (char **) calloc(m->nkeys, sizeof(char *));
        if (NULL == m->scopes || NULL == m->keys) {
            rc = PMIX_ERR_NOMEM;
        }
    }
    for (k = 0; PMIX_SUCCESS == rc && k < m->nkeys; k++) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, c->peer, &buf, &m->scopes[k], &cnt, PMIX_SCOPE);
        if (PMIX_SUCCESS == rc) {
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, c->peer, &buf, &m->keys[k], &cnt, PMIX_STRING);
        }
    }
    /* and nothing after it */
    m->ok = (PMIX_SUCCESS == rc && buf.unpack_ptr == buf.base_ptr + buf.bytes_used);
    PMIX_DESTRUCT(&buf);
}

static void free_notice(notice_t *m)
{
    if (NULL != m->keys) {
        for (size_t k = 0; k < m->nkeys; k++) {
            free(m->keys[k]);
        }
    }
    free(m->keys);
    free(m->scopes);
    memset(m, 0, sizeof(*m));
}

/* one notice of proc, naming exactly these keys with these scopes */
static bool is_notice(const notice_t *m, const char *nspace, pmix_rank_t rank, size_t nkeys,
                      const char *const *keys, const pmix_scope_t *scopes)
{
    if (!m->ok || !PMIX_CHECK_NSPACE_STRICT(m->proc.nspace, nspace) || rank != m->proc.rank ||
        nkeys != m->nkeys) {
        return false;
    }
    for (size_t k = 0; k < nkeys; k++) {
        if (NULL == m->keys[k] || 0 != strcmp(keys[k], m->keys[k]) ||
            scopes[k] != m->scopes[k]) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* the deletions, made on the progress thread                          */
/* ------------------------------------------------------------------ */

static client_t a0 = {NS_A, 0, 0, NULL, -1, -1}; /* rank 0 of NS_A */
static client_t a1 = {NS_A, 1, 0, NULL, -1, -1}; /* rank 1, which deletes */
static client_t b0 = {NS_B, 0, 0, NULL, -1, -1};
static client_t c0 = {NS_C, 0, 0, NULL, -1, -1};

static const char *keys3[] = {"dn.key.1", "dn.key.2", "dn.key.3"};
static const pmix_scope_t scopes3[] = {PMIX_DEL_LOCAL, PMIX_DEL_REMOTE, PMIX_DEL_GLOBAL};

static void delete_one(void *arg)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(arg);

    PMIX_LOAD_PROCID(&proc, NS_A, 1);
    pmix_server_notify_deleted(&proc, PMIX_DEL_LOCAL, keys3[0], a1.peer);
}

static void delete_three(void *arg)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(arg);

    PMIX_LOAD_PROCID(&proc, NS_A, 1);
    pmix_server_deleted_begin();
    for (int k = 0; k < 3; k++) {
        pmix_server_notify_deleted(&proc, scopes3[k], keys3[k], a1.peer);
    }
    pmix_server_deleted_end();
}

static void delete_two_procs(void *arg)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(arg);

    pmix_server_deleted_begin();
    PMIX_LOAD_PROCID(&proc, NS_A, 0);
    pmix_server_notify_deleted(&proc, PMIX_DEL_REMOTE, keys3[0], NULL);
    pmix_server_notify_deleted(&proc, PMIX_DEL_REMOTE, keys3[1], NULL);
    PMIX_LOAD_PROCID(&proc, NS_A, 1);
    pmix_server_notify_deleted(&proc, PMIX_DEL_REMOTE, keys3[2], NULL);
    pmix_server_deleted_end();
}

/* a commit from rank 1 of NS_A deleting the three keys, as a client's
 * PMIx_Commit sends one: a PMIX_DEL_LOCAL block of key-only kvals */
static pmix_status_t commit_status;
static void commit_three(void *arg)
{
    pmix_buffer_t *msg, bkt;
    pmix_scope_t scope = PMIX_DEL_LOCAL;
    pmix_kval_t kv;
    pmix_value_t v;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(arg);

    msg = PMIX_NEW(pmix_buffer_t);
    PMIX_CONSTRUCT(&bkt, pmix_buffer_t);
    PMIX_VALUE_CONSTRUCT(&v);
    PMIX_BFROPS_PACK(rc, a1.peer, msg, &scope, 1, PMIX_SCOPE);
    for (int k = 0; PMIX_SUCCESS == rc && k < 3; k++) {
        kv.key = (char *) keys3[k];
        kv.value = &v;
        PMIX_BFROPS_PACK(rc, a1.peer, &bkt, &kv, 1, PMIX_KVAL);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, a1.peer, msg, &bkt, 1, PMIX_BUFFER);
    }
    PMIX_DESTRUCT(&bkt);
    commit_status = (PMIX_SUCCESS == rc) ? pmix_server_commit(a1.peer, msg) : rc;
    PMIX_RELEASE(msg);
}

/* enough deleted keys, gathered, to pass the most one notice carries */
#define NBIG   3000
#define BIGLEN 400
static void delete_big(void *arg)
{
    pmix_proc_t proc;
    char key[BIGLEN + 1];
    PMIX_HIDE_UNUSED_PARAMS(arg);

    PMIX_LOAD_PROCID(&proc, NS_A, 1);
    memset(key, 'k', BIGLEN);
    key[BIGLEN] = '\0';
    pmix_server_deleted_begin();
    for (int k = 0; k < NBIG; k++) {
        snprintf(key, sizeof(key), "dn.big.%06d", k);
        key[13] = 'k'; // keep the full length
        pmix_server_notify_deleted(&proc, PMIX_DEL_LOCAL, key, a1.peer);
    }
    pmix_server_deleted_end();
}

/* a namespace this server holds only a copy of - not registered by the
 * host - whose holder approved NS_C's client */
#define NS_COPY "dn-copy"
static void hold_copy(void *arg)
{
    pmix_namespace_t *nptr = PMIX_NEW(pmix_namespace_t);
    PMIX_HIDE_UNUSED_PARAMS(arg);

    nptr->nspace = strdup(NS_COPY);
    pmix_list_append(&pmix_globals.nspaces, &nptr->super);
    (void) pmix_server_access_approve(nptr, c0.uid, (gid_t) c0.uid);
}

static void delete_copy(void *arg)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(arg);

    PMIX_LOAD_PROCID(&proc, NS_COPY, 0);
    pmix_server_notify_deleted(&proc, PMIX_DEL_REMOTE, keys3[0], NULL);
}

static void delete_unheld(void *arg)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(arg);

    PMIX_LOAD_PROCID(&proc, "dn-not-held", 0);
    pmix_server_notify_deleted(&proc, PMIX_DEL_INTERNAL, keys3[0], NULL);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    notice_t m;
    uid_t grant;
    client_t *all[] = {&a0, &a1, &b0, &c0};
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    if (PMIX_SUCCESS != (rc = PMIx_server_init(&mymodule, NULL, 0))) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    a0.uid = a1.uid = uid_of(1);
    b0.uid = uid_of(2);
    c0.uid = uid_of(3);
    grant = c0.uid;
    report("the jobs are registered",
           PMIX_SUCCESS == register_job(NS_A, a0.uid, &grant) &&
           PMIX_SUCCESS == register_job(NS_B, b0.uid, NULL) &&
           PMIX_SUCCESS == register_job(NS_C, c0.uid, NULL));
    for (size_t n = 0; n < 4; n++) {
        on_progress_thread(make_client, all[n]);
    }
    if (NULL == a0.peer || NULL == a1.peer || NULL == b0.peer || NULL == c0.peer) {
        report("the stand-in clients", false);
        goto done;
    }

    /* one deletion */
    on_progress_thread(delete_one, NULL);
    read_notice(&a0, &m);
    report("a deletion reaches the job's own client",
           is_notice(&m, NS_A, 1, 1, keys3, scopes3));
    free_notice(&m);
    read_notice(&c0, &m);
    report("...and a client of a user the job grants access",
           is_notice(&m, NS_A, 1, 1, keys3, scopes3));
    free_notice(&m);
    report("...but not a client of a user it does not", !arrives(&b0, 300));
    report("...nor the client that asked for it", !arrives(&a1, 0));

    /* three, gathered */
    on_progress_thread(delete_three, NULL);
    read_notice(&a0, &m);
    report("three gathered deletions reach a client as one notice of all three",
           is_notice(&m, NS_A, 1, 3, keys3, scopes3));
    free_notice(&m);
    report("...and only that one", !arrives(&a0, 300));
    read_notice(&c0, &m);
    report("...and the same to the client granted access",
           is_notice(&m, NS_A, 1, 3, keys3, scopes3));
    free_notice(&m);
    report("...and nothing to the client not granted it", !arrives(&b0, 0));

    /* two processes, gathered */
    on_progress_thread(delete_two_procs, NULL);
    {
        const pmix_scope_t rs[] = {PMIX_DEL_REMOTE, PMIX_DEL_REMOTE};
        const char *k2[] = {keys3[2]};

        read_notice(&a1, &m);
        report("gathered deletions of two processes: one notice for the first",
               is_notice(&m, NS_A, 0, 2, keys3, rs));
        free_notice(&m);
        read_notice(&a1, &m);
        report("...and one for the second", is_notice(&m, NS_A, 1, 1, k2, rs));
        free_notice(&m);
        report("...and no more", !arrives(&a1, 300));
        /* and the same to the others */
        read_notice(&a0, &m);
        report("...as for the others", is_notice(&m, NS_A, 0, 2, keys3, rs));
        free_notice(&m);
        read_notice(&a0, &m);
        report("...for both processes", is_notice(&m, NS_A, 1, 1, k2, rs));
        free_notice(&m);
        read_notice(&c0, &m);
        free_notice(&m);
        read_notice(&c0, &m);
        free_notice(&m);
        report("...and no more to anyone",
               !arrives(&a0, 300) && !arrives(&c0, 0) && !arrives(&b0, 0));
    }

    /* a client's commit of three deletes */
    on_progress_thread(commit_three, NULL);
    {
        const pmix_scope_t ls[] = {PMIX_DEL_LOCAL, PMIX_DEL_LOCAL, PMIX_DEL_LOCAL};

        report("a commit of three deletes is taken", PMIX_SUCCESS == commit_status);
        read_notice(&a0, &m);
        report("...and sends a client one notice of all three",
               is_notice(&m, NS_A, 1, 3, keys3, ls));
        free_notice(&m);
        read_notice(&c0, &m);
        report("...and the client granted access the same",
               is_notice(&m, NS_A, 1, 3, keys3, ls));
        free_notice(&m);
        report("...and no more, and nothing to the committer or the client not granted access",
               !arrives(&a0, 300) && !arrives(&c0, 0) && !arrives(&a1, 0) && !arrives(&b0, 0));
    }

    /* more gathered than one notice carries */
    on_progress_thread(delete_big, NULL);
    {
        size_t total = 0, first = 0, nnotices = 0;

        while (total < NBIG) {
            read_notice(&a0, &m);
            if (!m.ok) {
                free_notice(&m);
                break;
            }
            if (0 == nnotices) {
                first = m.nkeys;
            }
            total += m.nkeys;
            ++nnotices;
            free_notice(&m);
        }
        report("gathered keys past 1 MiB of names arrive in more than one notice",
               NBIG == total && 1 < nnotices && NBIG > first);
        report("...each of them under 1 MiB and a key of names",
               first * (BIGLEN + 1) < 1024 * 1024 + BIGLEN + 1);
        /* the granted client was sent the same */
        total = 0;
        while (total < NBIG) {
            read_notice(&c0, &m);
            if (!m.ok) {
                free_notice(&m);
                break;
            }
            total += m.nkeys;
            free_notice(&m);
        }
        report("...and all of them reach the client granted access", NBIG == total);
    }

    /* a job held only as a copy: the identities its holder approved */
    on_progress_thread(hold_copy, NULL);
    on_progress_thread(delete_copy, NULL);
    {
        const pmix_scope_t rs[] = {PMIX_DEL_REMOTE};

        read_notice(&c0, &m);
        report("a deletion in a job held as a copy reaches an approved client",
               is_notice(&m, NS_COPY, 0, 1, keys3, rs));
        free_notice(&m);
        report("...and no client its holder did not approve",
               !arrives(&a0, 300) && !arrives(&a1, 0) && !arrives(&b0, 0));
    }

    /* a job this server holds no namespace for */
    on_progress_thread(delete_unheld, NULL);
    {
        const pmix_scope_t is[] = {PMIX_DEL_INTERNAL};

        bool all_told = true;

        for (size_t n = 0; n < 4; n++) {
            read_notice(all[n], &m);
            all_told = all_told && is_notice(&m, "dn-not-held", 0, 1, keys3, is);
            free_notice(&m);
        }
        report("a deletion in a job this server holds nothing for reaches everyone", all_told);
    }

done:
    for (size_t n = 0; n < 4; n++) {
        on_progress_thread(drop_client, all[n]);
        if (0 <= all[n]->far) {
            close(all[n]->far);
        }
    }
    printf("\nResults: %d failed\n", failures);
    if (PMIX_SUCCESS != (rc = PMIx_server_finalize())) {
        fprintf(stderr, "PMIx_server_finalize failed: %s\n", PMIx_Error_string(rc));
    }
    return (0 == failures) ? 0 : 1;
}
