/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* The membership of the groups this server's clients belong to.
 *
 * A group is recorded when it forms: a synchronous construct when the host
 * answers it, an invited group when it completes - by the leader's server
 * as it announces the group, and by any other server with a member among
 * its clients when the host delivers the announcement. An ID is the one
 * group's until it is destructed: the same formation reported again - the
 * leader's server hearing its own announcement, or a host answering each
 * bootstrap up-call apart - changes nothing, and another membership under
 * an ID still held is refused, the record kept. A member that leaves is
 * removed, a destruct drops the group, and so does the departure of the
 * last member that is a client here - noticed when that member leaves, or
 * when its job is deregistered.
 *
 * The record is what lets a client name a group - by its ID, with
 * PMIX_RANK_WILDCARD for every member or a group rank for one - in a
 * fence, connect, disconnect, group construct or destruct, or a get, and
 * have this server expand it. A client from v7.0 on keeps no membership of
 * its own when its server does this; see pmix_client_server_has_groups().
 *
 * Everything here runs on the progress thread. */

#include "src/include/pmix_config.h"

#include "src/include/pmix_stdint.h"

#include "pmix_common.h"

#include <string.h>

#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_show_help.h"

#include "pmix_server_ops.h"

static pmix_list_t groups;
static bool initialized = false;

/* The groups by ID. Every proc a fence, connect or get names is looked up
 * here, since any might be a group, so the lookup must not walk them all */
typedef struct grp_node {
    struct grp_node *next;
    pmix_group_t *grp;
    uint32_t hash;
} grp_node_t;

static grp_node_t **buckets = NULL;
static size_t nbuckets = 0;
static uint32_t seed = 0;

static void grpmbr_init(void)
{
    if (!initialized) {
        PMIX_CONSTRUCT(&groups, pmix_list_t);
        initialized = true;
    }
}

/* add a group to the list and the index */
static pmix_status_t grp_add(pmix_group_t *grp)
{
    grp_node_t *node, *next, **tbl;
    size_t n, max;

    if (nbuckets <= pmix_list_get_size(&groups)) {
        max = (0 == nbuckets) ? 64 : 2 * nbuckets;
        tbl = (grp_node_t **) calloc(max, sizeof(grp_node_t *));
        if (NULL == tbl) {
            return PMIX_ERR_NOMEM;
        }
        if (0 == nbuckets) {
            seed = pmix_util_hash_seed(tbl);
        }
        for (n = 0; n < nbuckets; n++) {
            for (node = buckets[n]; NULL != node; node = next) {
                next = node->next;
                node->next = tbl[node->hash & (max - 1)];
                tbl[node->hash & (max - 1)] = node;
            }
        }
        free(buckets);
        buckets = tbl;
        nbuckets = max;
    }
    node = (grp_node_t *) malloc(sizeof(grp_node_t));
    if (NULL == node) {
        return PMIX_ERR_NOMEM;
    }
    node->grp = grp;
    node->hash = pmix_util_hash_nspace(seed, grp->grpid);
    node->next = buckets[node->hash & (nbuckets - 1)];
    buckets[node->hash & (nbuckets - 1)] = node;
    pmix_list_append(&groups, &grp->super);
    return PMIX_SUCCESS;
}

/* take a group off both, and release it */
static void grp_remove(pmix_group_t *grp)
{
    grp_node_t *node, **prev;

    prev = &buckets[pmix_util_hash_nspace(seed, grp->grpid) & (nbuckets - 1)];
    for (node = *prev; NULL != node; prev = &node->next, node = *prev) {
        if (node->grp == grp) {
            *prev = node->next;
            free(node);
            break;
        }
    }
    pmix_list_remove_item(&groups, &grp->super);
    PMIX_RELEASE(grp);
}

/* PMIx_server_finalize: a later PMIx_server_init in the same process
 * starts with nothing recorded */
void pmix_server_grpmbr_finalize(void)
{
    grp_node_t *node;
    size_t n;

    if (!initialized) {
        return;
    }
    for (n = 0; n < nbuckets; n++) {
        while (NULL != (node = buckets[n])) {
            buckets[n] = node->next;
            free(node);
        }
    }
    free(buckets);
    buckets = NULL;
    nbuckets = 0;
    PMIX_LIST_DESTRUCT(&groups);
    initialized = false;
}

/* Byte-equal namespaces. PMIX_CHECK_NSPACE reads an empty name as a
 * wildcard, and an empty name never names a group */
static bool same_nspace(const char *a, const char *b)
{
    if (NULL == a || NULL == b) {
        return false;
    }
    return (0 == strncmp(a, b, PMIX_MAX_NSLEN));
}

static bool same_proc(const pmix_proc_t *a, const pmix_proc_t *b)
{
    return same_nspace(a->nspace, b->nspace) && a->rank == b->rank;
}

pmix_group_t *pmix_server_grp_find(const char *grpid)
{
    const grp_node_t *node;
    uint32_t hash;

    if (0 == nbuckets || PMIx_Nspace_invalid(grpid)) {
        return NULL;
    }
    hash = pmix_util_hash_nspace(seed, grpid);
    for (node = buckets[hash & (nbuckets - 1)]; NULL != node; node = node->next) {
        if (hash == node->hash && same_nspace(node->grp->grpid, grpid)) {
            return node->grp;
        }
    }
    return NULL;
}

/* A group ID names a group, and a namespace names a job; a process is
 * addressed by either, so one string must not be both. A namespace counts
 * here when it is ours, the host registered it (nlocalprocs is set), or a
 * client or tool of it is known (a rank is listed) - not when the only
 * sign of it is data a dmodex reply brought for procs elsewhere */
bool pmix_server_grp_id_is_nspace(const char *grpid)
{
    pmix_namespace_t *ns;

    if (PMIx_Nspace_invalid(grpid)) {
        return false;
    }
    if (same_nspace(grpid, pmix_globals.myid.nspace)) {
        return true;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (same_nspace(ns->nspace, grpid) &&
            (SIZE_MAX != ns->nlocalprocs || 0 < pmix_list_get_size(&ns->ranks))) {
            return true;
        }
    }
    return false;
}

/* Whether a membership is the one recorded, in whatever order either lists
 * it: a synchronous construct keeps the host's order, an invited group is
 * sorted, and the same formation can reach us both ways */
static bool same_membership(const pmix_group_t *grp, const pmix_proc_t *members, size_t nmembers)
{
    pmix_proc_t *a = NULL, *b = NULL;
    bool same = false;
    size_t n;

    if (grp->nmbrs != nmembers) {
        return false;
    }
    PMIX_PROC_CREATE(a, nmembers);
    PMIX_PROC_CREATE(b, nmembers);
    if (NULL == a || NULL == b) {
        goto done;
    }
    memcpy(a, grp->members, nmembers * sizeof(pmix_proc_t));
    memcpy(b, members, nmembers * sizeof(pmix_proc_t));
    qsort(a, nmembers, sizeof(pmix_proc_t), pmix_util_compare_proc);
    qsort(b, nmembers, sizeof(pmix_proc_t), pmix_util_compare_proc);
    for (n = 0; n < nmembers; n++) {
        if (!same_proc(&a[n], &b[n])) {
            goto done;
        }
    }
    same = true;

done:
    if (NULL != a) {
        PMIX_PROC_FREE(a, nmembers);
    }
    if (NULL != b) {
        PMIX_PROC_FREE(b, nmembers);
    }
    return same;
}

/* The procs that are here - this server itself and its connected clients -
 * with a wildcard for each of their jobs, so that a member with a wildcard
 * rank is found by any of them. The number of one is 0 for this server, or
 * one more than its place among the clients */
static pmix_status_t local_procs(pmix_proc_set_t *set)
{
    const pmix_peer_t *peer;
    const char *nspace;
    pmix_rank_t rank;
    pmix_status_t rc;
    int n;

    rc = pmix_proc_set_init(set, 0, false);
    for (n = -1; PMIX_SUCCESS == rc && n < pmix_server_globals.clients.size; n++) {
        if (0 > n) {
            nspace = pmix_globals.myid.nspace;
            rank = pmix_globals.myid.rank;
        } else {
            peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
            if (NULL == peer || NULL == peer->info || NULL == peer->info->pname.nspace) {
                continue;
            }
            nspace = peer->info->pname.nspace;
            rank = peer->info->pname.rank;
        }
        rc = pmix_proc_set_add(set, nspace, rank, n + 1);
        if (PMIX_SUCCESS == rc) {
            rc = pmix_proc_set_add(set, nspace, PMIX_RANK_WILDCARD, n + 1);
        }
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        pmix_proc_set_fini(set);
    }
    return rc;
}

/* The process a group is counted for: the first of its members connected
 * here. NULL if that is this server, or none is */
static pmix_rank_info_t *group_holder(const pmix_proc_t *members, size_t nmembers)
{
    pmix_rank_info_t *info = NULL;
    pmix_proc_set_t locals;
    pmix_peer_t *peer;
    size_t n, num;

    if (PMIX_SUCCESS != local_procs(&locals)) {
        return NULL;
    }
    for (n = 0; n < nmembers; n++) {
        if (pmix_proc_set_has(&locals, members[n].nspace, members[n].rank, &num)) {
            if (0 < num) {
                peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients,
                                                                   (int) num - 1);
                info = peer->info;
            }
            break;
        }
    }
    pmix_proc_set_fini(&locals);
    return info;
}

pmix_status_t pmix_server_grp_record(const char *grpid, const pmix_proc_t *members,
                                     size_t nmembers, size_t ctxid, bool notterm, bool sort)
{
    pmix_group_t *grp;
    pmix_rank_info_t *holder;
    pmix_proc_t *mbrs = NULL;

    if (PMIx_Nspace_invalid(grpid) || NULL == members || 0 == nmembers) {
        return PMIX_ERR_BAD_PARAM;
    }
    grpmbr_init();
    PMIX_PROC_CREATE(mbrs, nmembers);
    if (NULL == mbrs) {
        return PMIX_ERR_NOMEM;
    }
    memcpy(mbrs, members, nmembers * sizeof(pmix_proc_t));
    /* a synchronous construct keeps the host's order - every member is
     * handed the same array, and group ranks count across it in the order
     * PMIX_GROUP_MEMBERSHIP reports. An invited group has always been
     * recorded sorted by its members; keep that, so a group rank names the
     * same process for a client of any version */
    if (sort) {
        qsort(mbrs, nmembers, sizeof(pmix_proc_t), pmix_util_compare_proc);
    }

    grp = pmix_server_grp_find(grpid);
    if (NULL != grp && NULL != grp->members) {
        PMIX_PROC_FREE(mbrs, nmembers);
        if (!same_membership(grp, members, nmembers)) {
            /* the host completed a construct over an ID a group still holds
             * here - one it should have refused. Keep the group that is,
             * and say so: its members would otherwise be answered as
             * someone else's */
            pmix_show_help("help-pmix-server.txt", "group-id-in-use", true,
                           pmix_globals.myid.nspace, pmix_globals.myid.rank, grpid,
                           (unsigned long) grp->nmbrs, (unsigned long) nmembers);
            return PMIX_ERR_EXISTS;
        }
        /* the same formation again: what it adds is a context ID the first
         * report did not carry */
        if (SIZE_MAX == grp->ctxid) {
            grp->ctxid = ctxid;
        }
        return PMIX_SUCCESS;
    }
    holder = group_holder(mbrs, nmembers);
    if (NULL != holder && pmix_server_at_limit(holder->ngroups)) {
        PMIX_PROC_FREE(mbrs, nmembers);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    if (NULL == grp) {
        grp = PMIX_NEW(pmix_group_t);
        if (NULL == grp) {
            PMIX_PROC_FREE(mbrs, nmembers);
            return PMIX_ERR_NOMEM;
        }
        grp->grpid = strdup(grpid);
        if (NULL == grp->grpid) {
            PMIX_RELEASE(grp);
            PMIX_PROC_FREE(mbrs, nmembers);
            return PMIX_ERR_NOMEM;
        }
        if (PMIX_SUCCESS != grp_add(grp)) {
            PMIX_RELEASE(grp);
            PMIX_PROC_FREE(mbrs, nmembers);
            return PMIX_ERR_NOMEM;
        }
    }
    if (NULL != holder && NULL == grp->holder) {
        PMIX_RETAIN(holder);
        grp->holder = holder;
        ++holder->ngroups;
    }
    grp->members = mbrs;
    grp->nmbrs = nmembers;
    grp->ctxid = ctxid;
    grp->notterm = notterm;
    return PMIX_SUCCESS;
}

void pmix_server_grp_drop(const char *grpid)
{
    pmix_group_t *grp;

    grp = pmix_server_grp_find(grpid);
    if (NULL != grp) {
        grp_remove(grp);
    }
}

static bool any_local(const pmix_proc_set_t *locals, const pmix_proc_t *procs, size_t nprocs)
{
    size_t n;

    for (n = 0; n < nprocs; n++) {
        if (pmix_proc_set_has(locals, procs[n].nspace, procs[n].rank, NULL)) {
            return true;
        }
    }
    return false;
}

void pmix_server_grp_remove_member(const char *grpid, const pmix_proc_t *proc)
{
    pmix_group_t *grp;
    pmix_proc_set_t locals;
    size_t m, k;

    grp = pmix_server_grp_find(grpid);
    if (NULL == grp || NULL == proc) {
        return;
    }
    for (m = 0; m < grp->nmbrs; m++) {
        if (same_proc(&grp->members[m], proc)) {
            for (k = m + 1; k < grp->nmbrs; k++) {
                memcpy(&grp->members[k - 1], &grp->members[k], sizeof(pmix_proc_t));
            }
            --grp->nmbrs;
            break;
        }
    }
    if (PMIX_SUCCESS != local_procs(&locals)) {
        return;
    }
    if (!any_local(&locals, grp->members, grp->nmbrs)) {
        grp_remove(grp);
    }
    pmix_proc_set_fini(&locals);
}

void pmix_server_grp_sweep(void)
{
    pmix_group_t *grp, *gnext;
    pmix_proc_set_t locals;

    if (!initialized || 0 == pmix_list_get_size(&groups) ||
        PMIX_SUCCESS != local_procs(&locals)) {
        return;
    }
    PMIX_LIST_FOREACH_SAFE (grp, gnext, &groups, pmix_group_t) {
        if (!any_local(&locals, grp->members, grp->nmbrs)) {
            grp_remove(grp);
        }
    }
    pmix_proc_set_fini(&locals);
}

/* The members of one group by group rank. A member with a wildcard rank
 * stands for every process of its job, counted in rank order - and the
 * job's ranks need not be 0 through its size less one, since a job that
 * shrank keeps the numbers of the ranks that remain */
typedef struct {
    const pmix_group_t *grp;
    struct {
        size_t first;       // the group rank of the first process it stands for
        pmix_rank_t *ranks; // those of its job, or NULL for just itself
    } *mbrs;
    size_t nmbrs;           // members counted
    size_t nprocs;          // processes they stand for
    pmix_status_t rc;       // why the rest could not be counted, if any
} grp_ranks_t;

/* what one pmix_server_grp_expand() is working with */
typedef struct {
    pmix_proc_t *procs;     // the result
    size_t nprocs;
    size_t max;
    pmix_proc_set_t held;   // the procs in it
    pmix_proc_set_t seen;   // entries of the list already dealt with
    pmix_proc_set_t ranked; // group ID -> its place in "groups"
    grp_ranks_t *groups;
    size_t ngroups;
    size_t maxgroups;
} expand_t;

static pmix_status_t grow(void **array, size_t *max, size_t size)
{
    size_t want = (0 == *max) ? 16 : 2 * *max;
    void *tmp = realloc(*array, want * size);

    if (NULL == tmp) {
        return PMIX_ERR_NOMEM;
    }
    *array = tmp;
    *max = want;
    return PMIX_SUCCESS;
}

/* Add a proc to the result unless it is there. The name it is given has to
 * stay where it is, so it is the group's or the caller's, not the copy */
static pmix_status_t append_unique(expand_t *ex, const char *nspace, pmix_rank_t rank)
{
    pmix_status_t rc;

    if (pmix_proc_set_has(&ex->held, nspace, rank, NULL)) {
        return PMIX_SUCCESS;
    }
    if (ex->nprocs == ex->max) {
        rc = grow((void **) &ex->procs, &ex->max, sizeof(pmix_proc_t));
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    PMIX_LOAD_PROCID(&ex->procs[ex->nprocs], nspace, rank);
    ++ex->nprocs;
    return pmix_proc_set_add(&ex->held, nspace, rank, 0);
}

static void count_ranks(grp_ranks_t *gr)
{
    const pmix_proc_t *mbr;
    pmix_namespace_t *ns, *nptr;
    size_t i, nranks;

    for (i = 0; i < gr->grp->nmbrs; i++) {
        mbr = &gr->grp->members[i];
        gr->mbrs[i].first = gr->nprocs;
        gr->mbrs[i].ranks = NULL;
        nranks = 1;
        if (PMIX_RANK_WILDCARD == mbr->rank) {
            nptr = NULL;
            PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                if (same_nspace(ns->nspace, mbr->nspace)) {
                    nptr = ns;
                    break;
                }
            }
            if (NULL == nptr || 0 == nptr->nprocs) {
                /* without the job's size there is no counting past it */
                gr->rc = PMIX_ERR_NOT_FOUND;
                return;
            }
            gr->rc = pmix_server_job_ranks(nptr, &gr->mbrs[i].ranks, &nranks);
            if (PMIX_SUCCESS != gr->rc) {
                gr->mbrs[i].ranks = NULL;
                return;
            }
        }
        gr->nprocs += nranks;
        ++gr->nmbrs;
    }
}

/* The member at group rank "rank". The group is counted through once, for
 * all the ranks of it that the list names */
static pmix_status_t append_group_rank(expand_t *ex, const pmix_group_t *grp, pmix_rank_t rank)
{
    grp_ranks_t *gr;
    size_t n, lo, hi, mid;
    pmix_status_t rc;

    if (!pmix_proc_set_has(&ex->ranked, grp->grpid, 0, &n)) {
        n = ex->ngroups;
        if (n == ex->maxgroups) {
            rc = grow((void **) &ex->groups, &ex->maxgroups, sizeof(grp_ranks_t));
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
        gr = &ex->groups[n];
        memset(gr, 0, sizeof(*gr));
        gr->grp = grp;
        gr->mbrs = calloc(grp->nmbrs + 1, sizeof(*gr->mbrs));
        if (NULL == gr->mbrs) {
            return PMIX_ERR_NOMEM;
        }
        ++ex->ngroups;
        rc = pmix_proc_set_add(&ex->ranked, grp->grpid, 0, n);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        gr->rc = PMIX_SUCCESS;
        count_ranks(gr);
    }
    gr = &ex->groups[n];
    if (gr->nprocs <= rank) {
        /* past the ones that could be counted, or beyond the membership */
        return (PMIX_SUCCESS != gr->rc) ? gr->rc : PMIX_ERR_NOT_FOUND;
    }
    /* the last member whose first process is not past this rank - the one
     * before it if that stands for none */
    for (lo = 0, hi = gr->nmbrs; 1 < hi - lo;) {
        mid = lo + (hi - lo) / 2;
        if (gr->mbrs[mid].first <= rank) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    if (NULL != gr->mbrs[lo].ranks) {
        return append_unique(ex, grp->members[lo].nspace,
                             gr->mbrs[lo].ranks[rank - gr->mbrs[lo].first]);
    }
    return append_unique(ex, grp->members[lo].nspace, grp->members[lo].rank);
}

pmix_status_t pmix_server_grp_expand(const pmix_proc_t *in, size_t nin, pmix_proc_t **out,
                                     size_t *nout)
{
    expand_t ex;
    pmix_group_t *grp;
    pmix_status_t rc;
    size_t n, i;

    *out = NULL;
    *nout = 0;
    memset(&ex, 0, sizeof(ex));
    rc = pmix_proc_set_init(&ex.held, nin, false);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_proc_set_init(&ex.seen, nin, false);
    }
    if (PMIX_SUCCESS == rc) {
        rc = pmix_proc_set_init(&ex.ranked, 0, false);
    }
    for (n = 0; PMIX_SUCCESS == rc && n < nin; n++) {
        /* one named again adds nothing */
        if (pmix_proc_set_has(&ex.seen, in[n].nspace, in[n].rank, NULL)) {
            continue;
        }
        rc = pmix_proc_set_add(&ex.seen, in[n].nspace, in[n].rank, n);
        if (PMIX_SUCCESS != rc) {
            break;
        }
        grp = pmix_server_grp_find(in[n].nspace);
        if (NULL == grp) {
            rc = append_unique(&ex, in[n].nspace, in[n].rank);
        } else if (PMIX_RANK_WILDCARD == in[n].rank) {
            /* every member - and a group with none left names nobody,
             * which is reported rather than contributing no participant */
            if (0 == grp->nmbrs) {
                rc = PMIX_ERR_NOT_FOUND;
            }
            for (i = 0; PMIX_SUCCESS == rc && i < grp->nmbrs; i++) {
                rc = append_unique(&ex, grp->members[i].nspace, grp->members[i].rank);
            }
        } else {
            rc = append_group_rank(&ex, grp, in[n].rank);
        }
    }
    pmix_proc_set_fini(&ex.held);
    pmix_proc_set_fini(&ex.seen);
    pmix_proc_set_fini(&ex.ranked);
    for (n = 0; n < ex.ngroups; n++) {
        for (i = 0; i < ex.groups[n].nmbrs; i++) {
            free(ex.groups[n].mbrs[i].ranks);
        }
        free(ex.groups[n].mbrs);
    }
    free(ex.groups);
    if (PMIX_SUCCESS != rc) {
        free(ex.procs);
        return rc;
    }
    *out = ex.procs;
    *nout = ex.nprocs;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_grp_expand_procs(pmix_proc_t **procs, size_t *nprocs)
{
    pmix_proc_t *out = NULL;
    size_t nout = 0, n;
    pmix_status_t rc;

    if (NULL == *procs || 0 == *nprocs || !initialized || 0 == pmix_list_get_size(&groups)) {
        return PMIX_SUCCESS;
    }
    /* This is on the path of every fence and connect, and the expansion
     * rebuilds the array - leave one that names no group as it came */
    for (n = 0; n < *nprocs; n++) {
        if (NULL != pmix_server_grp_find((*procs)[n].nspace)) {
            break;
        }
    }
    if (n == *nprocs) {
        return PMIX_SUCCESS;
    }
    rc = pmix_server_grp_expand(*procs, *nprocs, &out, &nout);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_PROC_FREE(*procs, *nprocs);
    *procs = out;
    *nprocs = nout;
    return PMIX_SUCCESS;
}

bool pmix_server_grp_is_participant(const pmix_peer_t *peer, const pmix_proc_t *procs,
                                    size_t nprocs)
{
    pmix_proc_t me;
    size_t n;

    if (NULL == peer || NULL == peer->info || NULL == peer->info->pname.nspace) {
        return false;
    }
    PMIX_LOAD_PROCID(&me, peer->info->pname.nspace, peer->info->pname.rank);
    /* a request the server makes itself is its host's */
    if (same_proc(&me, &pmix_globals.myid)) {
        return true;
    }
    for (n = 0; n < nprocs; n++) {
        /* the ranks that cover the caller are the ones the client library
         * accepts - see pmix_client_proc_is_included */
        if (same_nspace(procs[n].nspace, me.nspace) &&
            (PMIX_RANK_WILDCARD == procs[n].rank || PMIX_RANK_LOCAL_NODE == procs[n].rank ||
             PMIX_RANK_LOCAL_PEERS == procs[n].rank || procs[n].rank == me.rank)) {
            return true;
        }
    }
    return false;
}

pmix_status_t pmix_server_grp_others(const char *grpid, const pmix_proc_t *self,
                                     pmix_proc_t **out, size_t *nout)
{
    pmix_group_t *grp;
    pmix_proc_t *procs = NULL;
    size_t m, n = 0;
    bool member = false;

    *out = NULL;
    *nout = 0;
    grp = pmix_server_grp_find(grpid);
    if (NULL == grp) {
        return PMIX_ERR_NOT_FOUND;
    }
    /* only a member has a rest of the group */
    for (m = 0; m < grp->nmbrs; m++) {
        if (same_proc(&grp->members[m], self)) {
            member = true;
            break;
        }
    }
    if (!member) {
        return PMIX_ERR_NOT_A_MEMBER;
    }
    if (0 < grp->nmbrs) {
        PMIX_PROC_CREATE(procs, grp->nmbrs);
        if (NULL == procs) {
            return PMIX_ERR_NOMEM;
        }
    }
    for (m = 0; m < grp->nmbrs; m++) {
        if (same_proc(&grp->members[m], self)) {
            continue;
        }
        memcpy(&procs[n], &grp->members[m], sizeof(pmix_proc_t));
        ++n;
    }
    if (0 == n && NULL != procs) {
        PMIX_PROC_FREE(procs, grp->nmbrs);
        procs = NULL;
    }
    *out = procs;
    *nout = n;
    return PMIX_SUCCESS;
}

void pmix_server_grp_host_event(pmix_status_t status, const pmix_proc_t *source,
                                const pmix_info_t *info, size_t ninfo)
{
    const char *grpid = NULL;
    const pmix_proc_t *members = NULL, *affected = NULL;
    size_t n, nmembers = 0, ctxid = SIZE_MAX;
    pmix_proc_set_t locals;

    if (PMIX_GROUP_CONSTRUCT_COMPLETE != status && PMIX_GROUP_LEFT != status) {
        return;
    }
    /* check each type before reading the union - an event can be raised
     * by anyone */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID)) {
            if (PMIX_STRING == info[n].value.type) {
                grpid = info[n].value.data.string;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_MEMBERSHIP)) {
            if (PMIX_DATA_ARRAY == info[n].value.type && NULL != info[n].value.data.darray &&
                PMIX_PROC == info[n].value.data.darray->type &&
                NULL != info[n].value.data.darray->array) {
                members = (const pmix_proc_t *) info[n].value.data.darray->array;
                nmembers = info[n].value.data.darray->size;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_CONTEXT_ID)) {
            if (PMIX_SUCCESS != PMIx_Value_get_number(&info[n].value, &ctxid, PMIX_SIZE)) {
                ctxid = SIZE_MAX;
            }
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC)) {
            if (PMIX_PROC == info[n].value.type) {
                affected = info[n].value.data.proc;
            }
        }
    }
    if (PMIx_Nspace_invalid(grpid) || NULL == source) {
        return;
    }

    if (PMIX_GROUP_LEFT == status) {
        /* a process leaves a group only for itself */
        if (NULL == affected) {
            affected = source;
        } else if (!same_proc(affected, source)) {
            return;
        }
        pmix_server_grp_remove_member(grpid, affected);
        return;
    }

    /* PMIX_GROUP_CONSTRUCT_COMPLETE: an invited group, announced by the
     * leader's server through the host - clients cannot raise it (see
     * server_only_group_event). Record it if any of its members is ours.
     * Another membership under an ID still held here is refused and said
     * so by the record; the members it would have made ours have heard
     * the announcement, but this server answers for the group that is */
    if (PMIX_GROUP_CONSTRUCT_COMPLETE != status || NULL == members) {
        return;
    }
    if (PMIX_SUCCESS != local_procs(&locals)) {
        return;
    }
    if (any_local(&locals, members, nmembers)) {
        (void) pmix_server_grp_record(grpid, members, nmembers, ctxid, false, true);
    }
    pmix_proc_set_fini(&locals);
}
