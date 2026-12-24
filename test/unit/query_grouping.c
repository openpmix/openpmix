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
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static pmix_status_t myquery(pmix_proc_t *proct, pmix_query_t *queries, size_t nqueries,
                             pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t *info;
    size_t n, m, ninfo = 0;
    uint32_t v = 1;
    PMIX_HIDE_UNUSED_PARAMS(proct);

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

static pmix_server_module_t mymodule = {
    .query = myquery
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

int main(int argc, char **argv)
{
    pmix_query_t *q, *alone;
    pmix_info_t *results = NULL;
    size_t nresults = 0, n;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    setvbuf(stdout, NULL, _IOLBF, 0);
    fprintf(stdout, "=== a query's unresolved keys reach the host together ===\n");
    rc = PMIx_server_init(&mymodule, NULL, 0);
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

    PMIx_server_finalize();
    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail && 0 < npass) ? 0 : 1;
}
