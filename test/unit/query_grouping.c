/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * What the host is asked when part of a query cannot be answered here.
 *
 * PMIx_Query_info answers what it can from the local datastore and hands
 * the rest to the host's query upcall. The keys of one query that are
 * left over stay together in one query, carrying that query's
 * qualifiers, so the host sees the question as the caller put it rather
 * than once per key. Keys from different queries stay in different
 * queries, since each carries its own qualifiers.
 *
 * If the host refuses, the caller is given what was answered here, and
 * PMIX_ERR_PARTIAL_SUCCESS.
 *
 * When several queries ask for the same key with different qualifiers, the
 * host is asked each of those by itself, and its answer is returned with
 * the qualifiers of the query, as a PMIX_QUALIFIED_VALUE. Every other
 * answer is returned under its own key. All of that is checked for a query
 * the host's own process makes, and for one a tool makes of the server.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define KEY_A "qgrp.a"
#define KEY_B "qgrp.b"
#define KEY_C "qgrp.c"
#define QUAL  "qgrp.qual"

static int npass = 0, nfail = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        npass++;
    } else {
        nfail++;
    }
}

/* what the host was asked */
static size_t seen_nqueries = 0;
static char **seen_keys[4] = {NULL};
static size_t seen_nqual[4] = {0};
static char *seen_qual[4] = {NULL};

/* the host has no answer */
static bool refuse = false;
/* what the host answers with once it has accepted, and whether it has
 * an answer to give with that */
static pmix_status_t answer_with = PMIX_SUCCESS;
static bool answer_has = false;

/* a host that answers a key with the qualifier it was asked with, so an
 * answer returned with another query's qualifier shows */
static bool echo = false;
static size_t ncalls = 0, most_queries = 0;
/* the qualifier it has no answer for, the one it answers with a qualified
 * value of its own, and the one on which it drops the tool that asked */
static const char *unknown = NULL;
#define QUAL_OWN  "own"
#define QUAL_DROP "drop"

static void drop_tool(void)
{
    pmix_peer_t *peer;
    int n;

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL != peer && 0 <= peer->sd) {
            shutdown(peer->sd, SHUT_RDWR);
        }
    }
}

static pmix_status_t echo_query(pmix_query_t *queries, size_t nqueries,
                                pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t info[16];
    const char *qual;
    size_t n, m, ninfo = 0;
    bool missing = false;

    ++ncalls;
    if (nqueries > most_queries) {
        most_queries = nqueries;
    }
    for (n = 0; n < nqueries; n++) {
        qual = "none";
        for (m = 0; m < queries[n].nqual; m++) {
            if (PMIX_CHECK_KEY(&queries[n].qualifiers[m], QUAL)) {
                qual = queries[n].qualifiers[m].value.data.string;
            }
        }
        if (0 == strcmp(qual, QUAL_DROP)) {
            drop_tool();
            missing = true;
            continue;
        }
        if (0 == strcmp(qual, QUAL_OWN) && ninfo < 16) {
            pmix_data_array_t *darray;
            pmix_info_t *iptr;

            PMIX_INFO_CONSTRUCT(&info[ninfo]);
            PMIX_LOAD_KEY(info[ninfo].key, PMIX_QUALIFIED_VALUE);
            PMIX_DATA_ARRAY_CREATE(darray, 2, PMIX_INFO);
            iptr = (pmix_info_t *) darray->array;
            PMIX_INFO_LOAD(&iptr[0], queries[n].keys[0], qual, PMIX_STRING);
            PMIX_INFO_LOAD(&iptr[1], QUAL, qual, PMIX_STRING);
            PMIX_INFO_SET_QUALIFIER(&iptr[1]);
            info[ninfo].value.type = PMIX_DATA_ARRAY;
            info[ninfo].value.data.darray = darray;
            ++ninfo;
            continue;
        }
        if (NULL != unknown && 0 == strcmp(qual, unknown)) {
            missing = true;
            continue;
        }
        for (m = 0; NULL != queries[n].keys[m] && ninfo < 16; m++) {
            PMIX_INFO_LOAD(&info[ninfo], queries[n].keys[m], qual, PMIX_STRING);
            ++ninfo;
        }
    }
    if (0 == ninfo) {
        cbfunc(PMIX_ERR_NOT_FOUND, NULL, 0, cbdata, NULL, NULL);
    } else {
        cbfunc(missing ? PMIX_ERR_PARTIAL_SUCCESS : PMIX_SUCCESS, info, ninfo, cbdata, NULL,
               NULL);
    }
    for (n = 0; n < ninfo; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return PMIX_SUCCESS;
}

static pmix_status_t myquery(pmix_proc_t *proct, pmix_query_t *queries, size_t nqueries,
                             pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t *info;
    size_t n, m, ninfo = 0;
    uint32_t v = 1;
    PMIX_HIDE_UNUSED_PARAMS(proct);

    if (echo) {
        return echo_query(queries, nqueries, cbfunc, cbdata);
    }
    if (refuse) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (PMIX_SUCCESS != answer_with) {
        /* its answer, after it accepted the request */
        PMIX_INFO_CREATE(info, 1);
        PMIX_INFO_LOAD(&info[0], KEY_B, &v, PMIX_UINT32);
        cbfunc(answer_with, answer_has ? info : NULL, answer_has ? 1 : 0, cbdata, NULL, NULL);
        PMIX_INFO_FREE(info, 1);
        return PMIX_SUCCESS;
    }
    seen_nqueries = nqueries;
    for (n = 0; n < nqueries; n++) {
        ninfo += PMIx_Argv_count(queries[n].keys);
        if (n < 4) {
            seen_keys[n] = PMIx_Argv_copy(queries[n].keys);
            seen_nqual[n] = queries[n].nqual;
            for (m = 0; m < queries[n].nqual; m++) {
                if (PMIX_CHECK_KEY(&queries[n].qualifiers[m], QUAL) &&
                    PMIX_STRING == queries[n].qualifiers[m].value.type) {
                    seen_qual[n] = strdup(queries[n].qualifiers[m].value.data.string);
                }
            }
        }
    }
    /* answer each key, so the caller gets everything it asked */
    PMIX_INFO_CREATE(info, ninfo);
    ninfo = 0;
    for (n = 0; n < nqueries; n++) {
        for (m = 0; NULL != queries[n].keys[m]; m++) {
            PMIX_INFO_LOAD(&info[ninfo], queries[n].keys[m], &v, PMIX_UINT32);
            ninfo++;
        }
    }
    cbfunc(PMIX_SUCCESS, info, ninfo, cbdata, NULL, NULL);
    PMIX_INFO_FREE(info, ninfo);
    return PMIX_SUCCESS;
}

static void tool_connected_fn(pmix_info_t *info, size_t ninfo,
                              pmix_tool_connection_cbfunc_t cbfunc, void *cbdata)
{
    pmix_proc_t proc;
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    PMIX_LOAD_PROCID(&proc, "query-grouping-tool", 0);
    cbfunc(PMIX_SUCCESS, &proc, cbdata);
}

static pmix_server_module_t mymodule = {
    .query = myquery,
    .tool_connected = tool_connected_fn
};

static bool keys_are(size_t n, const char *k0, const char *k1)
{
    if (NULL == seen_keys[n]) {
        return false;
    }
    if (NULL == k1) {
        return 1 == PMIx_Argv_count(seen_keys[n]) && 0 == strcmp(k0, seen_keys[n][0]);
    }
    return 2 == PMIx_Argv_count(seen_keys[n]) && 0 == strcmp(k0, seen_keys[n][0]) &&
           0 == strcmp(k1, seen_keys[n][1]);
}

static bool has_key(pmix_info_t *results, size_t nresults, const char *key)
{
    for (size_t n = 0; n < nresults; n++) {
        if (PMIX_CHECK_KEY(&results[n], key)) {
            return true;
        }
    }
    return false;
}

/* how many entries for this function or key the answers hold, and of how
 * many answers */
static size_t count_attrs(const pmix_info_t *results, size_t nresults, const char *key,
                          size_t *nanswers)
{
    const pmix_info_t *in;
    size_t n, m, cnt = 0;

    *nanswers = 0;
    for (n = 0; n < nresults; n++) {
        if (!PMIX_CHECK_KEY(&results[n], PMIX_QUERY_ATTRIBUTE_SUPPORT)) {
            continue;
        }
        ++(*nanswers);
        in = (const pmix_info_t *) results[n].value.data.darray->array;
        for (m = 0; m < results[n].value.data.darray->size; m++) {
            if (PMIX_CHECK_KEY(&in[m], key)) {
                ++cnt;
            }
        }
    }
    return cnt;
}

/* A request is told of a function's attributes, and of the functions at a
 * level, once - however many of its queries, keys and qualifiers ask */
static void test_attr_repeats(void)
{
    char *attrs[] = {(char *) "PMIX_TIMEOUT", NULL};
    pmix_info_t *results = NULL;
    size_t nresults = 0, n, na;
    pmix_query_t *q;
    pmix_status_t rc;

    (void) PMIx_Register_attributes((char *) "host_one", attrs);
    (void) PMIx_Register_attributes((char *) "host_two", attrs);

    PMIX_QUERY_CREATE(q, 2);
    for (n = 0; n < 3; n++) {
        PMIx_Argv_append_nosize(&q[0].keys, PMIX_QUERY_ATTRIBUTE_SUPPORT);
    }
    q[0].nqual = 5;
    PMIX_INFO_CREATE(q[0].qualifiers, 5);
    PMIX_INFO_LOAD(&q[0].qualifiers[0], PMIX_HOST_ATTRIBUTES, "host_one", PMIX_STRING);
    PMIX_INFO_LOAD(&q[0].qualifiers[1], PMIX_HOST_ATTRIBUTES, "host_two", PMIX_STRING);
    PMIX_INFO_LOAD(&q[0].qualifiers[2], PMIX_HOST_ATTRIBUTES, "host_two,host_one", PMIX_STRING);
    PMIX_INFO_LOAD(&q[0].qualifiers[3], PMIX_HOST_FUNCTIONS, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&q[0].qualifiers[4], PMIX_HOST_FUNCTIONS, NULL, PMIX_BOOL);
    PMIx_Argv_append_nosize(&q[1].keys, PMIX_QUERY_ATTRIBUTE_SUPPORT);
    q[1].nqual = 1;
    PMIX_INFO_CREATE(q[1].qualifiers, 1);
    PMIX_INFO_LOAD(&q[1].qualifiers[0], PMIX_HOST_ATTRIBUTES, "host_two", PMIX_STRING);

    for (n = 0; n < 2; n++) {
        rc = PMIx_Query_info(q, 2, &results, &nresults);
        report((0 == n) ? "a query for attributes succeeds" : "and again", PMIX_SUCCESS == rc);
        report("each function's attributes are given once",
               1 == count_attrs(results, nresults, "host_two", &na) &&
                   1 == count_attrs(results, nresults, "host_one", &na));
        report("and so are the names of the functions",
               1 == count_attrs(results, nresults, PMIX_HOST_FUNCTIONS, &na));
        report("each qualifier that adds something has its answer", 3 == na);
        PMIX_INFO_FREE(results, nresults);
        results = NULL;
    }
    PMIX_QUERY_FREE(q, 2);
}

static void ask(pmix_query_t *q, const char *k0, const char *k1, const char *qual)
{
    PMIx_Argv_append_nosize(&q->keys, k0);
    if (NULL != k1) {
        PMIx_Argv_append_nosize(&q->keys, k1);
    }
    if (NULL != qual) {
        PMIX_QUERY_QUALIFIERS_CREATE(q, 1);
        PMIX_INFO_LOAD(&q->qualifiers[0], QUAL, qual, PMIX_STRING);
    }
}

/* how many answers of this value there are under the key itself */
static size_t plain(const pmix_info_t *results, size_t nresults, const char *key,
                    const char *value)
{
    size_t n, cnt = 0;

    for (n = 0; n < nresults; n++) {
        if (PMIX_CHECK_KEY(&results[n], key) && PMIX_STRING == results[n].value.type &&
            0 == strcmp(value, results[n].value.data.string)) {
            ++cnt;
        }
    }
    return cnt;
}

/* and how many are qualified values: the key and its value, and then
 * exactly this qualifier, marked as one */
static size_t qualified(const pmix_info_t *results, size_t nresults, const char *key,
                        const char *qual)
{
    const pmix_info_t *in;
    size_t n, cnt = 0;

    for (n = 0; n < nresults; n++) {
        if (!PMIX_CHECK_KEY(&results[n], PMIX_QUALIFIED_VALUE) ||
            PMIX_DATA_ARRAY != results[n].value.type ||
            PMIX_INFO != results[n].value.data.darray->type ||
            2 != results[n].value.data.darray->size) {
            continue;
        }
        in = (const pmix_info_t *) results[n].value.data.darray->array;
        if (PMIX_CHECK_KEY(&in[0], key) && 0 == strcmp(qual, in[0].value.data.string) &&
            PMIX_CHECK_KEY(&in[1], QUAL) && 0 == strcmp(qual, in[1].value.data.string) &&
            PMIx_Info_is_qualifier(&in[1])) {
            ++cnt;
        }
    }
    return cnt;
}

typedef struct {
    pmix_lock_t lock;
    pmix_status_t status;
    size_t ninfo;
    bool right;
} nbdata_t;

static void nbcb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                 pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    nbdata_t *nb = (nbdata_t *) cbdata;

    nb->status = status;
    nb->ninfo = ninfo;
    nb->right = (1 == qualified(info, ninfo, KEY_A, "one") &&
                 1 == qualified(info, ninfo, KEY_A, "two"));
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    PMIX_WAKEUP_THREAD(&nb->lock);
}

/* One key, asked for by several queries with qualifiers of their own */
static void test_qualified(void)
{
    pmix_info_t *res = NULL;
    size_t nres = 0;
    pmix_query_t *q;
    pmix_status_t rc;
    nbdata_t nb;

    echo = true;

    /* KEY_A differs between queries 0, 1 and 4; KEY_B is asked for once,
     * in a query with a KEY_A; KEY_C twice, with the same qualifier */
    PMIX_QUERY_CREATE(q, 5);
    ask(&q[0], KEY_A, KEY_B, "one");
    ask(&q[1], KEY_A, NULL, "two");
    ask(&q[2], KEY_C, NULL, "three");
    ask(&q[3], KEY_C, PMIX_QUERY_STABLE_ABI_VERSION, "three");
    ask(&q[4], KEY_A, NULL, NULL);
    ncalls = 0;
    most_queries = 0;
    rc = PMIx_Query_info(q, 5, &res, &nres);
    report("a key asked for with different qualifiers is answered", PMIX_SUCCESS == rc);
    report("each answer comes with the qualifier of its query",
           1 == qualified(res, nres, KEY_A, "one") && 1 == qualified(res, nres, KEY_A, "two"));
    report("the one asked for with no qualifier is as it was",
           1 == plain(res, nres, KEY_A, "none"));
    report("and a key only one query asks for", 1 == plain(res, nres, KEY_B, "one"));
    report("and one asked for twice with the same qualifier",
           2 == plain(res, nres, KEY_C, "three"));
    report("and one answered here", has_key(res, nres, PMIX_QUERY_STABLE_ABI_VERSION));
    report("and there is nothing else", 7 == nres);
    report("the host is asked the two by themselves, and the rest together",
           3 == ncalls && 4 == most_queries);
    PMIX_INFO_FREE(res, nres);

    /* no answer for one of them: the others are still given */
    unknown = "two";
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 2, &res, &nres);
    report("one of them not found is a partial success", PMIX_ERR_PARTIAL_SUCCESS == rc);
    report("...with the answers that were",
           2 == nres && 1 == qualified(res, nres, KEY_A, "one") &&
               1 == plain(res, nres, KEY_B, "one"));
    PMIX_INFO_FREE(res, nres);
    PMIX_QUERY_FREE(q, 5);

    /* nothing asked together, and nothing found */
    PMIX_QUERY_CREATE(q, 2);
    ask(&q[0], KEY_A, NULL, "two");
    PMIX_QUERY_QUALIFIERS_CREATE(&q[1], 2);
    PMIx_Argv_append_nosize(&q[1].keys, KEY_A);
    PMIX_INFO_LOAD(&q[1].qualifiers[0], QUAL, "two", PMIX_STRING);
    PMIX_INFO_LOAD(&q[1].qualifiers[1], PMIX_QUERY_REFRESH_CACHE, NULL, PMIX_BOOL);
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 2, &res, &nres);
    report("none of them found is the host's error",
           PMIX_ERR_NOT_FOUND == rc && NULL == res && 0 == nres);
    unknown = NULL;
    PMIX_QUERY_FREE(q, 2);

    /* the same qualifiers in another order are the same */
    PMIX_QUERY_CREATE(q, 2);
    PMIx_Argv_append_nosize(&q[0].keys, KEY_A);
    PMIx_Argv_append_nosize(&q[1].keys, KEY_A);
    PMIX_QUERY_QUALIFIERS_CREATE(&q[0], 2);
    PMIX_QUERY_QUALIFIERS_CREATE(&q[1], 2);
    PMIX_INFO_LOAD(&q[0].qualifiers[0], QUAL, "one", PMIX_STRING);
    PMIX_INFO_LOAD(&q[0].qualifiers[1], PMIX_QUERY_REFRESH_CACHE, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&q[1].qualifiers[0], PMIX_QUERY_REFRESH_CACHE, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&q[1].qualifiers[1], QUAL, "one", PMIX_STRING);
    ncalls = 0;
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 2, &res, &nres);
    report("the same qualifiers in another order do not differ",
           PMIX_SUCCESS == rc && 1 == ncalls && 2 == nres &&
               2 == plain(res, nres, KEY_A, "one"));
    PMIX_INFO_FREE(res, nres);
    PMIX_QUERY_FREE(q, 2);

    /* two of three alike: all three are told apart from each other by
     * their qualifiers */
    PMIX_QUERY_CREATE(q, 3);
    ask(&q[0], KEY_A, NULL, "one");
    ask(&q[1], KEY_A, NULL, "one");
    ask(&q[2], KEY_A, NULL, "two");
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 3, &res, &nres);
    report("queries alike among others that differ are each qualified",
           PMIX_SUCCESS == rc && 3 == nres && 2 == qualified(res, nres, KEY_A, "one") &&
               1 == qualified(res, nres, KEY_A, "two"));
    PMIX_INFO_FREE(res, nres);
    PMIX_QUERY_FREE(q, 3);

    /* a host that qualifies its answer: it is not qualified again */
    PMIX_QUERY_CREATE(q, 2);
    ask(&q[0], KEY_A, NULL, "one");
    ask(&q[1], KEY_A, NULL, QUAL_OWN);
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 2, &res, &nres);
    report("an answer the host qualified is returned as it is",
           PMIX_SUCCESS == rc && 2 == nres && 1 == qualified(res, nres, KEY_A, "one") &&
               1 == qualified(res, nres, KEY_A, QUAL_OWN));
    PMIX_INFO_FREE(res, nres);
    PMIX_QUERY_FREE(q, 2);

    /* a qualifier that only points at the caller's data: the answer has a
     * copy, for the caller may do what it likes with its own afterwards */
    PMIX_QUERY_CREATE(q, 2);
    ask(&q[0], KEY_A, NULL, "one");
    ask(&q[1], KEY_A, NULL, "two");
    PMIx_Info_persistent(&q[0].qualifiers[0]);
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 2, &res, &nres);
    q[0].qualifiers[0].value.data.string[0] = 'X';
    report("the qualifiers returned are the answer's own",
           PMIX_SUCCESS == rc && 1 == qualified(res, nres, KEY_A, "one"));
    PMIX_INFO_FREE(res, nres);
    free(q[0].qualifiers[0].value.data.string);
    PMIX_QUERY_FREE(q, 2);

    /* the non-blocking form, with somebody to call back and with nobody */
    PMIX_QUERY_CREATE(q, 2);
    ask(&q[0], KEY_A, NULL, "one");
    ask(&q[1], KEY_A, NULL, "two");
    memset(&nb, 0, sizeof(nb));
    PMIX_CONSTRUCT_LOCK(&nb.lock);
    rc = PMIx_Query_info_nb(q, 2, NULL, NULL);
    report("a request with no callback is accepted", PMIX_SUCCESS == rc);
    rc = PMIx_Query_info_nb(q, 2, nbcb, &nb);
    if (PMIX_SUCCESS == rc) {
        PMIX_WAIT_THREAD(&nb.lock);
    }
    report("the non-blocking form returns them too",
           PMIX_SUCCESS == rc && PMIX_SUCCESS == nb.status && 2 == nb.ninfo && nb.right);
    PMIX_DESTRUCT_LOCK(&nb.lock);
    PMIX_QUERY_FREE(q, 2);

    echo = false;
}

/* The same, asked by a tool: the server passes the host's answers back in
 * one flat list, and it is the tool's library that qualifies them */
static int run_tool(int urifd)
{
    char uri[2048];
    ssize_t len;
    pmix_info_t tinfo, *res = NULL;
    pmix_query_t *q;
    pmix_proc_t me;
    pmix_status_t rc;
    size_t nres = 0;

    len = read(urifd, uri, sizeof(uri) - 1);
    if (0 >= len) {
        return 1;
    }
    uri[len] = '\0';
    PMIX_INFO_LOAD(&tinfo, PMIX_SERVER_URI, uri, PMIX_STRING);
    rc = PMIx_tool_init(&me, &tinfo, 1);
    PMIX_INFO_DESTRUCT(&tinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_tool_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* the server adds the tool's identity to the qualifiers it passes to
     * the host: qualified() takes only those the tool gave */
    PMIX_QUERY_CREATE(q, 3);
    ask(&q[0], KEY_A, KEY_B, "one");
    ask(&q[1], KEY_A, NULL, "two");
    ask(&q[2], KEY_A, PMIX_QUERY_STABLE_ABI_VERSION, "missing");
    rc = PMIx_Query_info(q, 2, &res, &nres);
    report("tool: each answer comes with the qualifier of its query",
           PMIX_SUCCESS == rc && 3 == nres && 1 == qualified(res, nres, KEY_A, "one") &&
               1 == qualified(res, nres, KEY_A, "two") && 1 == plain(res, nres, KEY_B, "one"));
    PMIX_INFO_FREE(res, nres);

    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 3, &res, &nres);
    report("tool: one of them not found is a partial success",
           PMIX_ERR_PARTIAL_SUCCESS == rc && 4 == nres &&
               1 == qualified(res, nres, KEY_A, "one") &&
               1 == qualified(res, nres, KEY_A, "two"));
    PMIX_INFO_FREE(res, nres);

    /* this one is asked whole: one key the tool's library answers, and one
     * the host has no answer for */
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(&q[2], 1, &res, &nres);
    report("tool: the server's error is a partial success if some was found here",
           PMIX_ERR_PARTIAL_SUCCESS == rc && 1 == nres &&
               has_key(res, nres, PMIX_QUERY_STABLE_ABI_VERSION));
    PMIX_INFO_FREE(res, nres);
    PMIX_QUERY_FREE(q, 3);

    PMIX_QUERY_CREATE(q, 1);
    ask(&q[0], KEY_A, NULL, "missing");
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 1, &res, &nres);
    report("tool: and is the answer if nothing was",
           PMIX_ERR_NOT_FOUND == rc && NULL == res && 0 == nres);
    PMIX_QUERY_FREE(q, 1);

    /* the server is lost with the question unanswered - so this is last */
    PMIX_QUERY_CREATE(q, 1);
    ask(&q[0], KEY_A, PMIX_QUERY_STABLE_ABI_VERSION, QUAL_DROP);
    res = NULL;
    nres = 0;
    rc = PMIx_Query_info(q, 1, &res, &nres);
    report("tool: losing the server does not lose what was found here",
           PMIX_ERR_PARTIAL_SUCCESS == rc && 1 == nres &&
               has_key(res, nres, PMIX_QUERY_STABLE_ABI_VERSION));
    PMIX_INFO_FREE(res, nres);
    PMIX_QUERY_FREE(q, 1);

    PMIx_tool_finalize();
    return (0 == nfail && 5 == npass) ? 0 : 1;
}

static void test_tool(pid_t tool, int urifd)
{
    const char *uri;
    int status = 1;

    echo = true;
    unknown = "missing";
    uri = (NULL != pmix_ptl_base.listener.uri) ? pmix_ptl_base.listener.uri
                                               : pmix_ptl_base.local_listener.uri;
    if (NULL == uri || (ssize_t) strlen(uri) != write(urifd, uri, strlen(uri))) {
        report("the tool is given the server's address", false);
    }
    close(urifd);
    report("a tool's queries are answered the same way",
           tool == waitpid(tool, &status, 0) && WIFEXITED(status) && 0 == WEXITSTATUS(status));
    echo = false;
    unknown = NULL;
}

int main(int argc, char **argv)
{
    pmix_info_t sinfo;
    int uripipe[2];
    pid_t tool;
    pmix_query_t *q, *alone;
    pmix_info_t *results = NULL;
    size_t nresults = 0, n;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    setvbuf(stdout, NULL, _IOLBF, 0);
    fprintf(stdout, "=== a query's unresolved keys reach the host together ===\n");
    /* the tool is forked before either process has a library to inherit */
    if (0 != pipe(uripipe) || 0 > (tool = fork())) {
        fprintf(stderr, "could not start the tool\n");
        return 1;
    }
    if (0 == tool) {
        close(uripipe[1]);
        rc = run_tool(uripipe[0]);
        fflush(stdout);
        _exit(rc);
    }
    close(uripipe[0]);
    PMIX_INFO_LOAD(&sinfo, PMIX_SERVER_TOOL_SUPPORT, NULL, PMIX_BOOL);
    rc = PMIx_server_init(&mymodule, &sinfo, 1);
    PMIX_INFO_DESTRUCT(&sinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* query 0: one key answered here, between two the host must answer,
     *          with a qualifier;
     * query 1: one key for the host, with a different qualifier */
    PMIX_QUERY_CREATE(q, 2);
    PMIx_Argv_append_nosize(&q[0].keys, KEY_A);
    PMIx_Argv_append_nosize(&q[0].keys, PMIX_QUERY_STABLE_ABI_VERSION);
    PMIx_Argv_append_nosize(&q[0].keys, KEY_B);
    q[0].nqual = 1;
    PMIX_INFO_CREATE(q[0].qualifiers, 1);
    PMIX_INFO_LOAD(&q[0].qualifiers[0], QUAL, "first", PMIX_STRING);
    PMIx_Argv_append_nosize(&q[1].keys, KEY_C);
    q[1].nqual = 1;
    PMIX_INFO_CREATE(q[1].qualifiers, 1);
    PMIX_INFO_LOAD(&q[1].qualifiers[0], QUAL, "second", PMIX_STRING);

    rc = PMIx_Query_info(q, 2, &results, &nresults);
    report("the query succeeds", PMIX_SUCCESS == rc);
    report("the host is asked two queries, not one per key", 2 == seen_nqueries);
    report("the first holds both of its unanswered keys, in order",
           keys_are(0, KEY_A, KEY_B));
    report("and its own qualifier",
           1 == seen_nqual[0] && NULL != seen_qual[0] && 0 == strcmp("first", seen_qual[0]));
    report("the second holds its key", keys_are(1, KEY_C, NULL));
    report("and its own qualifier",
           1 == seen_nqual[1] && NULL != seen_qual[1] && 0 == strcmp("second", seen_qual[1]));
    report("the caller gets every key's answer",
           has_key(results, nresults, KEY_A) && has_key(results, nresults, KEY_B) &&
           has_key(results, nresults, KEY_C) &&
           has_key(results, nresults, PMIX_QUERY_STABLE_ABI_VERSION));

    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }

    /* the host refuses, so there is an answer to one key of three */
    refuse = true;
    results = NULL;
    nresults = 0;
    rc = PMIx_Query_info(q, 1, &results, &nresults);
    refuse = false;
    report("a query answered in part returns PMIX_ERR_PARTIAL_SUCCESS",
           PMIX_ERR_PARTIAL_SUCCESS == rc);
    report("and the part that was",
           has_key(results, nresults, PMIX_QUERY_STABLE_ABI_VERSION) &&
               !has_key(results, nresults, KEY_A));
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }

    /* it accepts, and then answers with an error; or with the status hosts
     * have used for some of the answers, and those */
    for (n = 0; n < 2; n++) {
        answer_with = (0 == n) ? PMIX_ERR_NOT_FOUND : PMIX_QUERY_PARTIAL_SUCCESS;
        answer_has = (1 == n);
        results = NULL;
        nresults = 0;
        rc = PMIx_Query_info(q, 1, &results, &nresults);
        report((0 == n) ? "so does one whose host answers with an error"
                        : "or with PMIX_QUERY_PARTIAL_SUCCESS",
               PMIX_ERR_PARTIAL_SUCCESS == rc);
        report("...and the part that was",
               has_key(results, nresults, PMIX_QUERY_STABLE_ABI_VERSION) &&
                   answer_has == has_key(results, nresults, KEY_B));
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
    }
    /* nothing is found anywhere: the host's error is the answer */
    answer_with = PMIX_ERR_NOT_FOUND;
    answer_has = false;
    results = NULL;
    nresults = 0;
    PMIX_QUERY_CREATE(alone, 1);
    PMIx_Argv_append_nosize(&alone->keys, KEY_C);
    rc = PMIx_Query_info(alone, 1, &results, &nresults);
    PMIX_QUERY_FREE(alone, 1);
    answer_with = PMIX_SUCCESS;
    report("the host's error is returned if there are no results",
           PMIX_ERR_NOT_FOUND == rc && NULL == results && 0 == nresults);

    PMIX_QUERY_FREE(q, 2);
    for (n = 0; n < 4; n++) {
        PMIx_Argv_free(seen_keys[n]);
        free(seen_qual[n]);
    }

    test_attr_repeats();
    test_qualified();
    test_tool(tool, uripipe[1]);

    PMIx_server_finalize();
    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail && 0 < npass) ? 0 : 1;
}
