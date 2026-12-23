/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016-2019 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016-2020 IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "src/include/pmix_socket_errno.h"
#include "src/include/pmix_stdint.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#include <fcntl.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_SOCKET_H
#    include <sys/socket.h>
#endif
#ifdef HAVE_SYS_UN_H
#    include <sys/un.h>
#endif
#ifdef HAVE_SYS_UIO_H
#    include <sys/uio.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_TIME_H
#    include <time.h>
#endif
#include <event.h>

#include "src/class/pmix_list.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"

#include "src/client/pmix_client_ops.h"
#include "pmix_server_ops.h"


/* The most group calls one connection may have waiting at once. A process
 * has one waiting for each group it is constructing or destructing at the
 * same moment, so this is far above what any uses */
#define PMIX_SERVER_MAX_GROUP_CALLS 1024

/* DEFINE A LOCAL GROUP COLLECTIVE TRACKER AND SHIFTER */
typedef struct {
    pmix_list_item_t super;
    char *id;
    int grpop;              // the group operation being tracked
    pmix_event_t ev;
    bool event_active;
    pmix_proc_t *pcs;
    size_t npcs;
    pmix_info_t *info;
    size_t ninfo;
    pmix_list_t mbrs;  // list of grp_trk_t - one per participant call; its
                       //    size is the number of local participants that have
                       //    contributed
    pmix_list_t departed;   // ranks lost (connection dropped) BEFORE contributing;
                            //    list of pmix_proclist_t, deduplicated by name.
                            //    Counted alongside mbrs so the construct can
                            //    complete on the survivors rather than hang.
                            //    See docs/how-things-work/collectives.
    pmix_list_t excluded;   // members left out of nlocal because they were lost
    uint32_t grow_epoch;    // pmix_server_globals.grow_epoch when nlocal was counted
                            //    when the block was counted - one that comes
                            //    back and contributes is counted in then
    uint32_t nduplicate;    // calls on mbrs from a member that had already called
                            //    through a connection it has since lost
    bool host_called;       // the block has been forwarded to the host - the
                            //    local phase is frozen
    void *host_trk;         // the grp_trk_t on mbrs whose participants the host
                            //    was given, which it may read until it answers
    bool awaiting_host;     // the host accepted this block and still owes it
                            //    exactly one completion, so the block must
                            //    outlive any sibling's completion
    bool answered;          // every participant on this block has been replied
                            //    to and the block is off grp_collectives; it is
                            //    kept alive only for the completion above
    bool def_complete;      // all local procs have been registered and the trk definition is complete
    uint32_t nlocal;        // number of local participants
    pmix_proc_t *listed;    // the participants the call that made the block
    size_t nlisted;         //    listed, when it listed them all, or the
                            //    leaders an "add members" call named - see
                            //    get_tracker
    bool solo;              // made for one follower or bootstrap call and handed
                            //    to the host with it - never joined by another
    bool addmembers;        // made by a PMIX_GROUP_ADD_MEMBERS call - joined
                            //    only by another such call
    bool expired;           // handed to the host early, with PMIX_ERR_TIMEOUT -
                            //    a call of its ID now is answered that (see
                            //    pmix_server_trk_expire)
} grp_block_t;
static void gbcon(grp_block_t *p)
{
    /* Kept although PMIX_NEW now zeroes the object: gbdes hands this
     * event to pmix_event_del, and the event_active guard is the only
     * thing between that and an unarmed record, so the state it depends
     * on is stated here rather than inherited from the allocator. Same
     * reason tcon memsets the fence tracker's. */
    memset(&p->ev, 0, sizeof(pmix_event_t));
    p->id = NULL;
    p->grpop = PMIX_GROUP_NONE;
    p->event_active = false;
    p->pcs = NULL;
    p->npcs = 0;
    p->info = NULL;
    p->ninfo = 0;
    PMIX_CONSTRUCT(&p->mbrs, pmix_list_t);
    PMIX_CONSTRUCT(&p->departed, pmix_list_t);
    PMIX_CONSTRUCT(&p->excluded, pmix_list_t);
    p->nduplicate = 0;
    p->host_called = false;
    p->host_trk = NULL;
    p->awaiting_host = false;
    p->answered = false;
    p->def_complete = false;
    p->nlocal = 0;
    p->grow_epoch = 0;
    p->listed = NULL;
    p->nlisted = 0;
    p->addmembers = false;
    p->solo = false;
    p->expired = false;
}
static void gbdes(grp_block_t *p)
{
    /* safety net: stop any still-armed local-phase timeout so it cannot fire
     * on freed memory (the normal paths delete it before releasing the block) */
    if (p->event_active) {
        pmix_event_del(&p->ev);
        p->event_active = false;
    }
    if (NULL != p->id) {
        free(p->id);
    }
    if (NULL != p->pcs) {
        PMIX_PROC_FREE(p->pcs, p->npcs);
    }
    if (NULL != p->info) {
        PMIX_INFO_FREE(p->info, p->ninfo);
    }
    if (NULL != p->listed) {
        PMIX_PROC_FREE(p->listed, p->nlisted);
    }
    PMIX_LIST_DESTRUCT(&p->mbrs);
    PMIX_LIST_DESTRUCT(&p->departed);
    PMIX_LIST_DESTRUCT(&p->excluded);
}
static PMIX_CLASS_INSTANCE(grp_block_t,
                           pmix_list_item_t,
                           gbcon, gbdes);

/* One per participating pmix_server_group() call. The timer, lock, id and
 * status flags a tracker used to carry were never read: the local phase is
 * timed, frozen and named by the BLOCK, which is the level the host and the
 * fault paths work at. */
typedef struct {
    pmix_list_item_t super;
    grp_block_t *blk;
    pmix_proc_t *pcs;
    size_t npcs;
    pmix_info_t *info;
    size_t ninfo;
    pmix_list_t local_cbs;  // list of pmix_server_caddy_t for sending result to the local participants
} grp_trk_t;
static void gtcon(grp_trk_t *t)
{
    t->blk = NULL;
    t->pcs = NULL;
    t->npcs = 0;
    t->info = NULL;
    t->ninfo = 0;
    PMIX_CONSTRUCT(&t->local_cbs, pmix_list_t);
}
static void gtdes(grp_trk_t *t)
{
    /* t->blk is a non-owning back-reference: the block owns its trackers
     * (they live on blk->mbrs and are freed by this destructor when the
     * block is released), so the tracker must NOT hold a reference on the
     * block - doing so forms a refcount cycle that leaks the entire block,
     * its trackers, and their queued participant caddies. */
    /* the tracker owns its copy of the participant array and the
     * info array handed to it by get_tracker */
    if (NULL != t->pcs) {
        PMIX_PROC_FREE(t->pcs, t->npcs);
    }
    if (NULL != t->info) {
        PMIX_INFO_FREE(t->info, t->ninfo);
    }
    PMIX_LIST_DESTRUCT(&t->local_cbs);
}
static PMIX_CLASS_INSTANCE(grp_trk_t,
                           pmix_list_item_t,
                           gtcon, gtdes);


typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_status_t status;
    pmix_info_t *info;
    size_t ninfo;
    grp_block_t *blk;
    pmix_release_cbfunc_t relfn;
    void *cbdata;
} grp_shifter_t;
static void scon(grp_shifter_t *p)
{
    memset(&p->ev, 0, sizeof(pmix_event_t));
    /* nothing in the tree ever waits on or wakes this lock - grpcbfunc's
     * callers are all told the answer through the participants' replies,
     * never through a lock. It is constructed and destructed only because
     * pthread_mutex_init may allocate. Do not read its presence as
     * evidence that a blocking waiter exists somewhere. */
    PMIX_CONSTRUCT_LOCK(&p->lock);
    p->status = PMIX_SUCCESS;
    p->info = NULL;
    p->ninfo = 0;
    p->blk = NULL;
    p->relfn = NULL;
    p->cbdata = NULL;
}
static void sdes(grp_shifter_t *p)
{
    PMIX_DESTRUCT_LOCK(&p->lock);
}
PMIX_EXPORT PMIX_CLASS_INSTANCE(grp_shifter_t,
                                pmix_object_t,
                                scon, sdes);


/* DEFINE LOCAL FUNCTIONS */
static pmix_status_t aggregate_info(grp_block_t *blk);
static void grp_set_participants(grp_block_t *blk, pmix_info_t **info, size_t *ninfo);
static bool grp_notify_termination(grp_block_t *blk);
static void forward_to_host(grp_block_t *blk);
static pmix_status_t grp_expire_block(grp_block_t *blk);

static void check_definition_complete(grp_block_t *blk)
{
    pmix_namespace_t *ns, *nptr;
    pmix_server_caddy_t *scd;
    size_t i, n;
    uint32_t nlocal = 0;
    grp_trk_t *trk;
    pmix_list_t gone;
    bool ended = false;

    if (blk->def_complete) {
        return;
    }
    /* a pass that gives up below may already have listed some of the
     * members it found lost, and by the pass that completes one of them may
     * be back - so each pass lists them afresh */
    PMIX_LIST_DESTRUCT(&blk->excluded);
    PMIX_CONSTRUCT(&blk->excluded, pmix_list_t);

    /* Count the MEMBERSHIP, once - not once per participant that named it.
     * Every non-bootstrap participant hands us the same membership array,
     * so walking every tracker on the block multiplied this count by the
     * number of calls received so far; the block's target then became one
     * its own participants could never reach, and it sat here for the life
     * of the server with all of them blocked in PMIx_Group_construct. It
     * only bit once more than one tracker was on the block before the
     * definition first became computable - a participant namespace that
     * had not registered yet, which is exactly the state
     * pmix_server_grp_check_pending() exists to resolve.
     *
     * The first tracker is the right one to read, and not merely the
     * cheapest: it is the array forward_to_host() and pmix_server_group()
     * hand to pmix_host_server.group as the group's membership, so
     * counting from anywhere else would have this predicate and the host
     * disagreeing about who is in the group. mbrs is never empty - a
     * tracker is appended to every block get_tracker creates. */
    trk = (grp_trk_t *) pmix_list_get_first(&blk->mbrs);
    for (i = 0; i < trk->npcs; i++) {
        /* is this nspace known to us? */
        nptr = NULL;
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(trk->pcs[i].nspace, ns->nspace)) {
                nptr = ns;
                break;
            }
        }
        if (NULL == nptr) {
            if (pmix_server_nspace_has_ended(trk->pcs[i].nspace)) {
                /* it was here, and is over: it has no local procs, and
                 * will not be registered. What becomes of a group that
                 * names it is for the host to say */
                ended = true;
                continue;
            }
            /* we don't know about this nspace - we need to
             * wait until it has been registered */
            return;
        }
        /* it is possible we know about this nspace because the host
         * has registered one or more clients via "register_client",
         * but the host has not yet called "register_nspace". There is
         * a very tiny race condition whereby this can happen due
         * to event-driven processing, but account for it here */
        if (SIZE_MAX == nptr->nlocalprocs) {
            /* delay processing until this nspace is registered */
            return;
        }
    }

    /* Every participating namespace is known, so count each one's local
     * members - once per namespace, and once per member however many
     * times the membership names it. Walking the membership and counting
     * an entry at a time set a target of one contribution per mention,
     * which a membership naming anyone twice could never reach. */
    PMIX_LIST_FOREACH (nptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == nptr->nlocalprocs) {
            /* the host has informed us that this nspace has no local procs */
            continue;
        }
        if (!pmix_server_count_local_participants(trk->pcs, trk->npcs, nptr, &n,
                                                  &blk->excluded)) {
            /* the membership lists ranks of this nspace individually,
             * and we don't know all of its local ranks yet - we'll
             * process it once all the procs are known */
            pmix_output_verbose(5, pmix_server_globals.group_output,
                                "check_definition_complete: all clients not registered nspace %s",
                                nptr->nspace);
            return;
        }
        nlocal += (uint32_t) n;
    }

    /* The count leaves out a member that has been lost (it is on
     * excluded). One that called before it was lost still has its call on
     * mbrs - a loss never removes a contribution - so it is counted in:
     * left out, its call would stand in for a member that has not called.
     * That happens when the definition could not be settled at the
     * member's call, and it was lost before it was. */
    PMIX_LIST_FOREACH (trk, &blk->mbrs, grp_trk_t) {
        PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
            if (NULL != scd->peer && NULL != scd->peer->info &&
                NULL != scd->peer->info->pname.nspace &&
                pmix_server_proclist_remove(&blk->excluded, scd->peer->info->pname.nspace,
                                            scd->peer->info->pname.rank)) {
                ++nlocal;
            }
        }
    }

    /* Nor does the count include a process of a job that has ended. One
     * that called before its job did is on mbrs all the same, and is
     * counted in for the same reason - once, however often it called */
    if (ended) {
        PMIX_CONSTRUCT(&gone, pmix_list_t);
        PMIX_LIST_FOREACH (trk, &blk->mbrs, grp_trk_t) {
            PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
                if (NULL == scd->peer || NULL == scd->peer->info ||
                    NULL == scd->peer->info->pname.nspace ||
                    !pmix_server_nspace_has_ended(scd->peer->info->pname.nspace)) {
                    continue;
                }
                if (!pmix_server_proclist_add(&gone, scd->peer->info->pname.nspace,
                                              scd->peer->info->pname.rank)) {
                    /* a short count would complete the block early */
                    PMIX_LIST_DESTRUCT(&gone);
                    return;
                }
            }
        }
        nlocal += (uint32_t) pmix_list_get_size(&gone);
        PMIX_LIST_DESTRUCT(&gone);
    }

    // if we get here, then we have completed definition of the block
    blk->def_complete = true;
    blk->nlocal = nlocal;
    /* the growth this count includes - see pmix_server_grp_rank_added */
    blk->grow_epoch = pmix_server_globals.grow_epoch;
}

/* The group analog of pmix_server_trk_complete: the block's definition must be
 * complete and every expected local participant must be accounted for - either
 * by having contributed (a member tracker on mbrs) or by having departed before
 * contributing (an entry on departed). Kept in the same shape as the
 * fence-family predicate. See docs/how-things-work/collectives. */
static bool grp_blk_locally_complete(grp_block_t *blk)
{
    if (!blk->def_complete) {
        return false;
    }
    return (pmix_list_get_size(&blk->mbrs) - blk->nduplicate +
            pmix_list_get_size(&blk->departed)) >= blk->nlocal;
}

/* A member's call has just joined the block - the group counterpart of
 * pmix_server_trk_join, and for the same three cases: one that already
 * called - on this connection, or on one it lost - is the same process
 * calling again, and is not counted twice; a member lost while the block
 * waited is taken off departed; and one left out when the block was
 * counted is counted in. The first holds whether or not the definition is
 * complete yet, since what it discounts is a call already on mbrs; the
 * other two correct nlocal, which is counted only when the definition
 * completes. */
static void grp_member_joined(grp_block_t *blk, grp_trk_t *trk, pmix_peer_t *peer)
{
    grp_trk_t *t, *tnext;
    pmix_server_caddy_t *scd;
    uint32_t nlive = 0, ngone = 0;
    bool same, live;

    if (NULL == peer || NULL == peer->info || NULL == peer->info->pname.nspace) {
        return;
    }
    if (blk->def_complete) {
        if (pmix_server_proclist_remove(&blk->departed, peer->info->pname.nspace,
                                        peer->info->pname.rank)) {
            return;
        }
        if (pmix_server_proclist_remove(&blk->excluded, peer->info->pname.nspace,
                                        peer->info->pname.rank)) {
            ++blk->nlocal;
            return;
        }
    }
    /* This call takes the place of any it made on a connection that has
     * since closed: nobody is left to answer there. The block holds one
     * such call for a rank, however many times it reconnects - and the one
     * whose participants the host was given, which stay until the block
     * goes */
    PMIX_LIST_FOREACH_SAFE (t, tnext, &blk->mbrs, grp_trk_t) {
        if (t == trk) {
            continue;
        }
        same = false;
        live = false;
        PMIX_LIST_FOREACH (scd, &t->local_cbs, pmix_server_caddy_t) {
            if (scd->peer->info == peer->info) {
                same = true;
                live = !scd->peer->closed || t == blk->host_trk;
                break;
            }
        }
        if (!same) {
            continue;
        }
        if (live) {
            ++nlive;
        } else {
            pmix_list_remove_item(&blk->mbrs, &t->super);
            PMIX_RELEASE(t);
            ++ngone;
        }
    }
    /* all of its calls but one are duplicates: of the ngone + nlive before
     * this one, and of the nlive + 1 there are now */
    if (0 < ngone + nlive) {
        blk->nduplicate = blk->nduplicate + 1 - ngone;
    }
}

/* how many group calls a connection has waiting to be answered */
static size_t peer_group_calls(const pmix_peer_t *peer)
{
    grp_block_t *blk;
    grp_trk_t *trk;
    pmix_server_caddy_t *scd;
    size_t n = 0;

    PMIX_LIST_FOREACH (blk, &pmix_server_globals.grp_collectives, grp_block_t) {
        PMIX_LIST_FOREACH (trk, &blk->mbrs, grp_trk_t) {
            PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
                if (scd->peer == peer) {
                    ++n;
                }
            }
        }
    }
    return n;
}

/* Order procs by namespace, then rank. Every special rank sorts above
 * every valid one */
static int grp_proc_order(const void *a, const void *b)
{
    const pmix_proc_t *pa = (const pmix_proc_t *) a;
    const pmix_proc_t *pb = (const pmix_proc_t *) b;
    int c;

    c = strncmp(pa->nspace, pb->nspace, PMIX_MAX_NSLEN);
    if (0 != c) {
        return c;
    }
    if (pa->rank < pb->rank) {
        return -1;
    }
    if (pa->rank > pb->rank) {
        return 1;
    }
    return 0;
}

/* A sorted copy of a membership with each proc in it once - the form
 * grp_lists_match compares */
static pmix_status_t grp_sorted_set(const pmix_proc_t *procs, size_t nprocs,
                                    pmix_proc_t **out, size_t *nout)
{
    pmix_proc_t *s;
    size_t n, m;

    *out = NULL;
    *nout = 0;
    if (NULL == procs || 0 == nprocs) {
        return PMIX_SUCCESS;
    }
    PMIX_PROC_CREATE(s, nprocs);
    if (NULL == s) {
        return PMIX_ERR_NOMEM;
    }
    memcpy(s, procs, nprocs * sizeof(pmix_proc_t));
    qsort(s, nprocs, sizeof(pmix_proc_t), grp_proc_order);
    for (n = 1, m = 1; n < nprocs; n++) {
        if (0 != grp_proc_order(&s[m - 1], &s[n])) {
            if (m != n) {
                memcpy(&s[m], &s[n], sizeof(pmix_proc_t));
            }
            ++m;
        }
    }
    *out = s;
    *nout = m;
    return PMIX_SUCCESS;
}

/* Whether the sorted ranks of one namespace, none of them a wildcard, are
 * every rank of that job - the procs its wildcard stands for. A job must
 * be registered with its size for its ranks to be taken as the whole job */
static bool grp_names_whole_job(const pmix_proc_t *seg, size_t n)
{
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_rank_t *ranks = NULL;
    size_t i, nranks = 0;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strncmp(ns->nspace, seg[0].nspace, PMIX_MAX_NSLEN)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || 0 == nptr->nprocs || n != nptr->nprocs) {
        return false;
    }
    /* the job's ranks need not be 0 through its size less one - a job
     * that shrank keeps the numbers of the ranks that remain */
    if (PMIX_SUCCESS != pmix_server_job_ranks(nptr, &ranks, &nranks) || n != nranks) {
        free(ranks);
        return false;
    }
    for (i = 0; i < n; i++) {
        if (seg[i].rank != ranks[i]) {
            break;
        }
    }
    free(ranks);
    return (i == n);
}

/* Whether two memberships, each sorted and without repeats
 * (grp_sorted_set), name the same procs. A namespace's wildcard is all of
 * that job's procs, so it matches a list of every one of them - and,
 * covering every other rank of its namespace, any list that carries the
 * wildcard too */
static bool grp_lists_match(const pmix_proc_t *a, size_t na, const pmix_proc_t *b, size_t nb)
{
    size_t i = 0, j = 0, ie, je, k;
    bool awild, bwild;

    while (i < na && j < nb) {
        if (0 != strncmp(a[i].nspace, b[j].nspace, PMIX_MAX_NSLEN)) {
            return false;
        }
        awild = false;
        for (ie = i; ie < na && 0 == strncmp(a[ie].nspace, a[i].nspace, PMIX_MAX_NSLEN); ie++) {
            if (PMIX_RANK_WILDCARD == a[ie].rank) {
                awild = true;
            }
        }
        bwild = false;
        for (je = j; je < nb && 0 == strncmp(b[je].nspace, b[j].nspace, PMIX_MAX_NSLEN); je++) {
            if (PMIX_RANK_WILDCARD == b[je].rank) {
                bwild = true;
            }
        }
        if (awild && !bwild) {
            if (!grp_names_whole_job(&b[j], je - j)) {
                return false;
            }
        } else if (bwild && !awild) {
            if (!grp_names_whole_job(&a[i], ie - i)) {
                return false;
            }
        } else if (!awild) {
            if ((ie - i) != (je - j)) {
                return false;
            }
            for (k = 0; k < ie - i; k++) {
                if (a[i + k].rank != b[j + k].rank) {
                    return false;
                }
            }
        }
        i = ie;
        j = je;
    }
    return (i == na && j == nb);
}

/* Whether an "add members" construct of this ID is collecting here */
static bool grp_addmembers_collecting(const char *grpid)
{
    grp_block_t *blk;

    PMIX_LIST_FOREACH(blk, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (!blk->solo && blk->addmembers && !blk->expired && 0 == strcmp(grpid, blk->id)) {
            return true;
        }
    }
    return false;
}

/* A call joins the block of its ID that is still collecting, or makes
 * one. It joins only an operation of its own kind made by the same
 * method - one ID is not shared between methods - and, when the call
 * that made the block listed all its participants, only as one of them
 * (PMIX_ERR_NOT_A_MEMBER otherwise) naming the same participants
 * (PMIX_ERR_BAD_PARAM otherwise). A recorded group's ID is checked by
 * the caller; this covers one still being constructed. An "add members"
 * leader names the leaders, so a block one of them made is joined only
 * by another "add members" leader naming the same leaders (any group
 * among them has been resolved to its members by the caller); any other
 * construct of its ID - another list of
 * leaders, the collective method, a bootstrap call - is told the ID is in
 * use (PMIX_ERR_EXISTS). The processes leaders name to add are not
 * compared: each leader may name its own. A follower's or bootstrap
 * call's block is never joined */
static pmix_status_t get_tracker(char *grpid, int op, bool bootstrap, bool follower,
                                 bool addmembers, const pmix_peer_t *peer,
                                 pmix_proc_t *procs, size_t nprocs,
                                 pmix_info_t *info, size_t ninfo,
                                 grp_block_t **block, grp_trk_t **tracker)
{
    grp_block_t *blk;
    grp_trk_t *trk;
    pmix_proc_t *mine = NULL;
    size_t nmine = 0;
    pmix_status_t rc;
    bool same;


    if (follower || bootstrap) {
        /* a bootstrap leader names only itself, so it cannot be judged a
         * leader of an "add members" construct: to it, that construct's
         * ID is in use */
        if (bootstrap && !follower && PMIX_GROUP_CONSTRUCT == op &&
            grp_addmembers_collecting(grpid)) {
            return PMIX_ERR_EXISTS;
        }
        // bootstrap operations maintain independent trackers
        // since we don't know who is going to participate as
        // a leader
        goto newblock;
    }

    /* see if we already have a block for this ID. A follower's or a
     * bootstrap participant's block is never joined: it is that one call's,
     * already with the host, and lists nobody - so a construct that found
     * one by ID joined it with no participant check and never reached the
     * host, and was answered with whatever the host made of the other
     * call */
    PMIX_LIST_FOREACH(blk, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (!blk->solo && 0 == strcmp(grpid, blk->id)) {
            /* gone to the host after it ran out of time: this caller missed
             * the deadline (pmix_server_trk_expire) */
            if (blk->expired && (PMIX_GROUP_NONE == blk->grpop || op == blk->grpop)) {
                return PMIX_ERR_TIMEOUT;
            }
            // we do - may this call join it?
            if (PMIX_GROUP_NONE != blk->grpop && op != blk->grpop) {
                return PMIX_ERR_BAD_PARAM;
            }
            if (blk->addmembers) {
                /* only a leader naming the leaders the starting call named
                 * joins it - the caller check has already found the caller
                 * among the leaders it names. To anyone else this ID
                 * belongs to a group being built */
                if (!addmembers || NULL == blk->listed) {
                    return PMIX_ERR_EXISTS;
                }
                rc = grp_sorted_set(procs, nprocs, &mine, &nmine);
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
                same = grp_lists_match(blk->listed, blk->nlisted, mine, nmine);
                if (NULL != mine) {
                    PMIX_PROC_FREE(mine, nmine);
                }
                if (!same) {
                    return PMIX_ERR_EXISTS;
                }
            } else {
                if (addmembers) {
                    return PMIX_ERR_BAD_PARAM;
                }
                if (NULL != blk->listed &&
                    !pmix_server_grp_is_participant(peer, blk->listed, blk->nlisted)) {
                    return PMIX_ERR_NOT_A_MEMBER;
                }
                if (NULL != blk->listed) {
                    rc = grp_sorted_set(procs, nprocs, &mine, &nmine);
                    if (PMIX_SUCCESS != rc) {
                        return rc;
                    }
                    same = grp_lists_match(blk->listed, blk->nlisted, mine, nmine);
                    if (NULL != mine) {
                        PMIX_PROC_FREE(mine, nmine);
                    }
                    if (!same) {
                        return PMIX_ERR_BAD_PARAM;
                    }
                }
            }
            // new signature, so create a tracker for it
            trk = PMIX_NEW(grp_trk_t);
            if (NULL == trk) {
                return PMIX_ERR_NOMEM;
            }
            if (0 < nprocs) {
                PMIX_PROC_CREATE(trk->pcs, nprocs);
                if (NULL == trk->pcs) {
                    PMIX_RELEASE(trk);
                    return PMIX_ERR_NOMEM;
                }
                trk->npcs = nprocs;
                memcpy(trk->pcs, procs, nprocs * sizeof(pmix_proc_t));
            }
            // non-owning back-reference - see gtdes
            trk->blk = blk;
            trk->info = info;
            trk->ninfo = ninfo;
            pmix_list_append(&blk->mbrs, &trk->super);
            *block = blk;
            *tracker = trk;
            check_definition_complete(blk);
            return PMIX_SUCCESS;
        }
    }

newblock:
    // new block
    blk = PMIX_NEW(grp_block_t);
    if (NULL == blk) {
        return PMIX_ERR_NOMEM;
    }
    blk->id = strdup(grpid);
    if (NULL == blk->id) {
        PMIX_RELEASE(blk);
        return PMIX_ERR_NOMEM;
    }
    blk->grpop = op;
    blk->addmembers = addmembers;
    if (!follower && !bootstrap && NULL != procs && 0 < nprocs) {
        rc = grp_sorted_set(procs, nprocs, &blk->listed, &blk->nlisted);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(blk);
            return rc;
        }
    }
    // setup a tracker for it
    trk = PMIX_NEW(grp_trk_t);
    if (NULL == trk) {
        PMIX_RELEASE(blk);
        return PMIX_ERR_NOMEM;
    }
    if (NULL != procs && 0 < nprocs) {
        PMIX_PROC_CREATE(trk->pcs, nprocs);
        if (NULL == trk->pcs) {
            PMIX_RELEASE(trk);
            PMIX_RELEASE(blk);
            return PMIX_ERR_NOMEM;
        }
        trk->npcs = nprocs;
        memcpy(trk->pcs, procs, nprocs * sizeof(pmix_proc_t));
    }
    /* nothing below here can fail, so it is safe to publish the block and
     * to take ownership of the caller's info array */
    pmix_list_append(&pmix_server_globals.grp_collectives, &blk->super);
    trk->blk = blk;
    trk->info = info;
    trk->ninfo = ninfo;
    pmix_list_append(&blk->mbrs, &trk->super);
    if (follower || bootstrap) {
        blk->solo = true;
        blk->def_complete = true;
    } else {
        check_definition_complete(blk);
    }
    *block = blk;
    *tracker = trk;
    return PMIX_SUCCESS;
}

/* Confirm an info really carries a data array of the element type we are
 * about to cast it to - see the header for why every array from a client
 * or from the host needs this. Shared with pmix_server_setup.c, which
 * screens the same group arrays when the host registers them directly. */
bool pmix_server_valid_darray(const pmix_info_t *info, pmix_data_type_t type,
                              size_t minsz)
{
    if (PMIX_DATA_ARRAY != info->value.type ||
        NULL == info->value.data.darray ||
        type != info->value.data.darray->type ||
        NULL == info->value.data.darray->array ||
        minsz > info->value.data.darray->size) {
        return false;
    }
    return true;
}

pmix_status_t pmix_server_process_grpinfo(size_t ctxid,
                                          pmix_info_t *pinfo,
                                          size_t npinfo)
{
    size_t m;
    pmix_kval_t kp;
    pmix_value_t val;
    pmix_data_array_t darray;
    pmix_info_t *piptr;
    pmix_status_t rc;
    pmix_proc_t procid;

    /* The first element in the array must be the procID of the process that
     * contributed this info. Every caller of this function hands it an array
     * that arrived over the wire - from a peer's group contribution or from
     * the host's setup blob - so neither the length nor the union member is
     * ours to assume: an empty array made this read past the end of the
     * allocation, and a PMIX_PROCID carrying anything but a pmix_proc_t made
     * the memcpy read from whatever shared the union. */
    if (0 == npinfo || NULL == pinfo ||
        !PMIX_CHECK_KEY(&pinfo[0], PMIX_PROCID) ||
        PMIX_PROC != pinfo[0].value.type ||
        NULL == pinfo[0].value.data.proc) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    memcpy(&procid, pinfo[0].value.data.proc, sizeof(pmix_proc_t));
    /* reconstruct each value as a qualified one based
     * on the ctxid */
    PMIX_CONSTRUCT(&kp, pmix_kval_t);
    kp.value = &val;
    kp.key = PMIX_QUALIFIED_VALUE;
    val.type = PMIX_DATA_ARRAY;
    for (m=1; m < npinfo; m++) {
        PMIX_DATA_ARRAY_CONSTRUCT(&darray, 2, PMIX_INFO);
        piptr = (pmix_info_t*)darray.array;
        if (NULL == piptr) {
            /* nothing screens this one - we index it on the next line */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return PMIX_ERR_NOMEM;
        }
        /* the primary value is in the first position */
        PMIX_INFO_XFER(&piptr[0], &pinfo[m]);
        /* add the context ID qualifier */
        PMIX_INFO_LOAD(&piptr[1], PMIX_GROUP_CONTEXT_ID, &ctxid, PMIX_SIZE);
        PMIX_INFO_SET_QUALIFIER(&piptr[1]);
        /* add it to the kval */
        val.data.darray = &darray;
        /* store it */
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &procid, PMIX_GLOBAL, &kp);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

/* Synthesize a PMIX_GROUP_MEMBER_FAILED event for each member that was lost
 * before contributing to this group operation (a surviving construct or a
 * destruct that requested PMIX_GROUP_NOTIFY_TERMINATION). This is done entirely
 * within the PMIx server so it works with any host environment, not just one
 * that knows how to generate the event: the loss is recorded in blk->departed by
 * the server's own lost-connection / voluntary-leave accounting (see
 * account_departed), so the event is produced the same way regardless of which
 * host runs the collective. It is delivered to the surviving local group
 * members registered for the event; members on other nodes are notified by
 * their own local server, which performs the identical accounting on its half
 * of the collective. Runs on the progress thread, so it uses the internal
 * notification path (pmix_server_notify_client_of_event thread-shifts) and
 * never the public PMIx_Notify_event, which cannot be called from the progress
 * thread. */
static void notify_local_members_of_loss(grp_block_t *blk)
{
    pmix_proclist_t *dp;
    pmix_info_t info[2];
    pmix_status_t rc;

    PMIX_LIST_FOREACH (dp, &blk->departed, pmix_proclist_t) {
        PMIX_INFO_LOAD(&info[0], PMIX_EVENT_AFFECTED_PROC, &dp->proc, PMIX_PROC);
        PMIX_INFO_LOAD(&info[1], PMIX_GROUP_ID, blk->id, PMIX_STRING);
        rc = pmix_server_notify_client_of_event(PMIX_GROUP_MEMBER_FAILED,
                                                &pmix_globals.myid, PMIX_RANGE_LOCAL,
                                                info, 2, NULL, NULL);
        PMIX_INFO_DESTRUCT(&info[0]);
        PMIX_INFO_DESTRUCT(&info[1]);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            PMIX_ERROR_LOG(rc);
        }
    }
}

static void _grpcbfunc(int sd, short args, void *cbdata)
{
    grp_shifter_t *scd = (grp_shifter_t *) cbdata;
    grp_block_t *blk = scd->blk, *bk, *nxt_bk;
    char *id;
    pmix_group_operation_t op;
    grp_trk_t *trk;
    pmix_server_caddy_t *cd;
    pmix_buffer_t *reply;
    pmix_status_t ret, rc;
    size_t n, ctxid = SIZE_MAX, nmembers = 0, nnonpart = 0;
    pmix_proc_t *members = NULL, *nonpart = NULL;
    bool ctxid_given = false;
    bool packed;
    pmix_info_t *iptr, *pinfo;
    size_t ninfo, npinfo;
    pmix_list_t grpinfo;
    pmix_info_caddy_t *g=NULL;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(scd);

    if (NULL == blk) {
        /* give them a release if they want it - this should
         * never happen, but protect against the possibility */
        if (NULL != scd->relfn) {
            scd->relfn(scd->cbdata);
        }
        PMIX_RELEASE(scd);
        return;
    }

    /* A sibling's completion already answered this block's participants and
     * took it off grp_collectives, leaving it alive for precisely this call
     * (see the sweep below). There is nobody left to reply to and nothing
     * left to store - let it go. This is the one early return the block's
     * participants do not pay for. */
    if (blk->answered) {
        blk->awaiting_host = false;
        PMIX_RELEASE(blk);
        if (NULL != scd->relfn) {
            scd->relfn(scd->cbdata);
        }
        PMIX_RELEASE(scd);
        return;
    }
    /* this completion discharges what the host owed for this block */
    blk->awaiting_host = false;

    PMIX_CONSTRUCT(&grpinfo, pmix_list_t);
    /* see if this group was assigned a context ID or collected data */
    for (n = 0; n < scd->ninfo; n++) {
        if (PMIX_CHECK_KEY(&scd->info[n], PMIX_GROUP_CONTEXT_ID)) {
            ret = PMIx_Value_get_number(&scd->info[n].value, &ctxid, PMIX_SIZE);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
            } else {
                ctxid_given = true;
            }

        } else if (PMIX_CHECK_KEY(&scd->info[n], PMIX_GROUP_MEMBERSHIP)) {
            if (!pmix_server_valid_darray(&scd->info[n], PMIX_PROC, 1)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                continue;
            }
            members = (pmix_proc_t*)scd->info[n].value.data.darray->array;
            nmembers = scd->info[n].value.data.darray->size;

        } else if (PMIX_CHECK_KEY(&scd->info[n], PMIX_COLLECTIVE_NONPARTICIPANTS)) {
            /* the members the host says never took part - for the
             * participants, whatever the outcome */
            if (!pmix_server_valid_darray(&scd->info[n], PMIX_PROC, 1)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                continue;
            }
            nonpart = (pmix_proc_t *) scd->info[n].value.data.darray->array;
            nnonpart = scd->info[n].value.data.darray->size;

        } else if (PMIX_CHECK_KEY(&scd->info[n], PMIX_GROUP_INFO_ARRAY) ||
                   PMIX_CHECK_KEY(&scd->info[n], PMIX_GROUP_INFO)) {
            if (!pmix_server_valid_darray(&scd->info[n], PMIX_INFO, 1)) {
                PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                continue;
            }
            g = PMIX_NEW(pmix_info_caddy_t);
            if (NULL == g) {
                continue;
            }
            g->info = &scd->info[n];
            pmix_list_append(&grpinfo, &g->super);

        }
    }

    // preserve the group id - every early return below must free it
    id = strdup(blk->id);
    if (NULL == id) {
        /* the reply loop below strcmp's against this, and it is the only
         * thing that answers the participants and frees the blocks. Losing
         * it hangs every one of them and leaks the blocks for the life of
         * the server, so there is nothing better to do than say so. */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_LIST_DESTRUCT(&grpinfo);
        if (NULL != scd->relfn) {
            scd->relfn(scd->cbdata);
        }
        PMIX_RELEASE(scd);
        return;
    }
    op = blk->grpop;

    // if group info was provided, then we need to store it
    // in our hash table too
    /* Every failure below reports itself through the reply loop rather
     * than returning here. Returning left the block on grp_collectives
     * with host_called already set, so nothing would ever complete it:
     * its participants waited forever and the block, its trackers and
     * their caddies leaked for the life of the server. */
    if (0 < pmix_list_get_size(&grpinfo)) {
        // must have been given a context ID
        if (!ctxid_given) {
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            scd->status = PMIX_ERR_BAD_PARAM;
            goto reply;
        }
        /* Each list member points to a pmix_info_t that contains
         * a data array of info from a given proc */
        PMIX_LIST_FOREACH(g, &grpinfo, pmix_info_caddy_t) {
            iptr = (pmix_info_t*)g->info->value.data.darray->array;
            ninfo = g->info->value.data.darray->size;

            if (PMIX_CHECK_KEY(g->info, PMIX_GROUP_INFO)) {
                // this is just a single array of group info
                rc = pmix_server_process_grpinfo(ctxid, iptr, ninfo);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    scd->status = rc;
                    goto reply;
                }
            } else {
                // contains an array of group info arrays
                for (n=0; n < ninfo; n++) {
                    if (!pmix_server_valid_darray(&iptr[n], PMIX_INFO, 1)) {
                        PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
                        scd->status = PMIX_ERR_TYPE_MISMATCH;
                        goto reply;
                    }
                    pinfo = (pmix_info_t*)iptr[n].value.data.darray->array;
                    npinfo = iptr[n].value.data.darray->size;
                    rc = pmix_server_process_grpinfo(ctxid, pinfo, npinfo);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        scd->status = rc;
                        goto reply;
                    }
                }
            }
        }
    }

reply:
    /* this server now holds the group's membership for its clients - see
     * pmix_server_grpmbr.c. Recorded before anyone is answered, so a
     * member that goes on to name the group finds it */
    if (PMIX_GROUP_CONSTRUCT == op && PMIX_SUCCESS == scd->status &&
        NULL != members && 0 < nmembers) {
        rc = pmix_server_grp_record(id, members, nmembers, ctxid_given ? ctxid : SIZE_MAX,
                                    grp_notify_termination(blk), false);
        if (PMIX_ERR_EXISTS == rc) {
            /* another group holds the ID here - the record said so. Our
             * participants are told the construct failed: answered as a
             * success, they would name a group whose record is another's */
            scd->status = PMIX_ERR_EXISTS;
        } else if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
    } else if (PMIX_GROUP_DESTRUCT == op) {
        /* a destruct ends the group whatever it reports, as it does for
         * each member */
        pmix_server_grp_drop(id);
    }

    // because bootstrap will have added multiple blocks to the collectives
    // for each bootstrap operation, cycle across the list to find them all -
    // a host that treats them as one operation answers only one of them, and
    // the participants on the rest are waiting on a reply nothing else will
    // send. Use the SAFE variant: matching blocks are removed (and usually
    // released) below, so we must cache the next pointer first.
    //
    // Only a sibling the host holds is answered, and only one of the same
    // operation: a block still collecting its local participants has
    // never been seen by the host, and one completed by this library
    // rather than the host has a completion of its own queued - answering
    // it here released it under that completion. The host's completion
    // for this ID says nothing about either. This loop releases blk when
    // it reaches it, so the siblings after it are compared with the
    // operation taken from blk above rather than with blk itself
    PMIX_LIST_FOREACH_SAFE(bk, nxt_bk, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (0 != strcmp(id, bk->id)) {
            continue;
        }
        if (bk != blk && (!bk->awaiting_host || bk->grpop != (int) op)) {
            continue;
        }
        PMIX_LIST_FOREACH(trk, &bk->mbrs, grp_trk_t) {
            pmix_output_verbose(2, pmix_server_globals.group_output,
                                "server:grpcbfunc processing WITH %d CALLBACKS",
                                (int) pmix_list_get_size(&trk->local_cbs));


            /* loop across all procs in the tracker, sending them the reply */
            PMIX_LIST_FOREACH (cd, &trk->local_cbs, pmix_server_caddy_t) {
                reply = PMIX_NEW(pmix_buffer_t);
                if (NULL == reply) {
                    continue;
                }
                /* Every pack failure below abandons the reply for THIS
                 * participant and moves on to the next one. It must not
                 * break out of the loop: the participants behind this one
                 * are waiting on a reply nobody else will send, and their
                 * caddies are freed a few lines below with the block. */
                /* setup the reply, starting with the returned status */
                PMIX_BFROPS_PACK(ret, cd->peer, reply, &scd->status, 1, PMIX_STATUS);
                if (PMIX_SUCCESS != ret) {
                    PMIX_ERROR_LOG(ret);
                    PMIX_RELEASE(reply);
                    continue;
                }
                if (PMIX_SUCCESS == scd->status && PMIX_GROUP_CONSTRUCT == op) {
                    /* add the final membership */
                    PMIX_BFROPS_PACK(ret, cd->peer, reply, &nmembers, 1, PMIX_SIZE);
                    if (PMIX_SUCCESS != ret) {
                        PMIX_ERROR_LOG(ret);
                        PMIX_RELEASE(reply);
                        continue;
                    }
                    if (0 < nmembers) {
                        PMIX_BFROPS_PACK(ret, cd->peer, reply, members, nmembers, PMIX_PROC);
                        if (PMIX_SUCCESS != ret) {
                            PMIX_ERROR_LOG(ret);
                            PMIX_RELEASE(reply);
                            continue;
                        }
                    }
                    /* if a ctxid was provided, pass it along */
                    PMIX_BFROPS_PACK(ret, cd->peer, reply, &ctxid_given, 1, PMIX_BOOL);
                    if (PMIX_SUCCESS != ret) {
                        PMIX_ERROR_LOG(ret);
                        PMIX_RELEASE(reply);
                        continue;
                    }
                    if (ctxid_given) {
                        PMIX_BFROPS_PACK(ret, cd->peer, reply, &ctxid, 1, PMIX_SIZE);
                        if (PMIX_SUCCESS != ret) {
                            PMIX_ERROR_LOG(ret);
                            PMIX_RELEASE(reply);
                            continue;
                        }
                    }
                    /* add any group info */
                    ninfo = pmix_list_get_size(&grpinfo);
                    PMIX_BFROPS_PACK(ret, cd->peer, reply, &ninfo, 1, PMIX_SIZE);
                    if (PMIX_SUCCESS != ret) {
                        PMIX_ERROR_LOG(ret);
                        PMIX_RELEASE(reply);
                        continue;
                    }
                    /* this one is nested a level deeper than its siblings,
                     * so a bare break escaped only the info loop and fell
                     * through to queue the reply it had just released */
                    packed = true;
                    if (0 < ninfo) {
                        PMIX_LIST_FOREACH(g, &grpinfo, pmix_info_caddy_t) {
                            PMIX_BFROPS_PACK(ret, cd->peer, reply, g->info, 1, PMIX_INFO);
                            if (PMIX_SUCCESS != ret) {
                                PMIX_ERROR_LOG(ret);
                                PMIX_RELEASE(reply);
                                packed = false;
                                break;
                            }
                        }
                    }
                    if (!packed) {
                        continue;
                    }
                }
                /* The members that never took part, when the host says.
                 * Appended after everything else - after the status alone
                 * when the construct failed - so a client that does not
                 * look for it stops reading before it, and one that does
                 * finds the end of the buffer when a server or host does
                 * not send it. */
                if (PMIX_GROUP_CONSTRUCT == op && 0 < nnonpart) {
                    PMIX_BFROPS_PACK(ret, cd->peer, reply, &nnonpart, 1, PMIX_SIZE);
                    if (PMIX_SUCCESS == ret) {
                        PMIX_BFROPS_PACK(ret, cd->peer, reply, nonpart, nnonpart, PMIX_PROC);
                    }
                    if (PMIX_SUCCESS != ret) {
                        PMIX_ERROR_LOG(ret);
                        PMIX_RELEASE(reply);
                        continue;
                    }
                }

                pmix_output_verbose(2, pmix_server_globals.group_output,
                                    "server:grp_cbfunc reply being sent to %s:%u",
                                    cd->peer->info->pname.nspace, cd->peer->info->pname.rank);
                PMIX_SERVER_QUEUE_REPLY(ret, cd->peer, cd->hdr.tag, reply);
                if (PMIX_SUCCESS != ret) {
                    PMIX_RELEASE(reply);
                }
            }
        }
        /* if any expected member was lost before contributing but the operation
         * still completed successfully on the survivors, tell the survivors
         * which members failed so fault-aware applications can react. This
         * applies to a construct that was allowed to survive the loss
         * (fault-tolerant collective tracking was requested) and to a destruct
         * for which termination notification was requested
         * (PMIX_GROUP_NOTIFY_TERMINATION). Skip it when the operation did not
         * complete successfully (status is not SUCCESS - e.g., a construct that
         * aborted): there is no surviving group to inform, and the participants
         * already learn of the outcome through the operation status. */
        if (PMIX_SUCCESS == scd->status &&
            0 < pmix_list_get_size(&bk->departed) &&
            (PMIX_GROUP_CONSTRUCT == bk->grpop ||
             (PMIX_GROUP_DESTRUCT == bk->grpop && grp_notify_termination(bk)))) {
            notify_local_members_of_loss(bk);
        }
        /* remove the block from the list */
        pmix_list_remove_item(&pmix_server_globals.grp_collectives, &bk->super);
        /* A block the host accepted owes us one completion, and the host is
         * entitled to read the procs and directives we handed it until that
         * completion runs. Freeing a sibling here therefore both pulled that
         * memory out from under an operation still in flight and left the
         * host holding a cbdata pointing at a freed block - which grpcbfunc
         * then wrote through and _grpcbfunc strdup'd from. Keep it alive,
         * marked as answered, and let its own completion above release it.
         * A host that treats the whole group as one operation and answers
         * once never sends that completion, so such a block is stranded
         * rather than freed; its participants have been answered either way,
         * which is the outcome that cannot be traded away. */
        if (bk->awaiting_host) {
            bk->answered = true;
        } else {
            PMIX_RELEASE(bk);
        }
    }

    /* we are done */
    PMIX_LIST_DESTRUCT(&grpinfo);
    free(id);
    if (NULL != scd->relfn) {
        scd->relfn(scd->cbdata);
    }
    PMIX_RELEASE(scd);
}

static void grpcbfunc(pmix_status_t status,
                      pmix_info_t *info, size_t ninfo, void *cbdata,
                      pmix_release_cbfunc_t relfn, void *relcbd)
{
    grp_block_t *blk = (grp_block_t *) cbdata;
    grp_shifter_t *scd;

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* we are shutting down and cannot thread-shift. The block is still
         * on the collectives list (it is removed only in _grpcbfunc), so
         * leave it there for finalize to reclaim via PMIX_LIST_DESTRUCT
         * rather than releasing the list's reference out from under it.
         * The host is still owed its release, though: this arm fires
         * precisely when an in-flight host completion lands during
         * PMIx_server_finalize, and the host process outlives us, so
         * whatever is dropped here is stranded for good. */
        if (NULL != relfn) {
            relfn(relcbd);
        }
        return;
    }

    pmix_output_verbose(2, pmix_server_globals.group_output,
                        "server:grpcbfunc called with %d info", (int) ninfo);

    if (NULL == blk) {
        /* nothing to do - but be sure to give them
         * a release if they want it */
        if (NULL != relfn) {
            relfn(relcbd);
        }
        return;
    }
    /* need to thread-shift this callback as it accesses global data */
    scd = PMIX_NEW(grp_shifter_t);
    if (NULL == scd) {
        /* nothing we can do - but honor the release contract with the
         * host's own release data, not the block we were handed */
        if (NULL != relfn) {
            relfn(relcbd);
        }
        return;
    }
    scd->status = status;
    scd->info = info;
    scd->ninfo = ninfo;
    scd->blk = blk;
    scd->relfn = relfn;
    scd->cbdata = relcbd;
    /* Driving the completion claims the block, exactly as handing it to the
     * host does - _grpcbfunc will remove it from grp_collectives and
     * release it. Until it runs the block is still on that list looking
     * complete and unclaimed, and the internal drives (the atomic-success
     * arms, and the two aggregate_info failures) did not set the flag: a
     * participant call arriving in that window found the block, appended
     * its caddy, decided the local phase was complete, and handed the same
     * block to the host a second time - which then completed on memory
     * _grpcbfunc had freed. Set it here rather than at the six call sites,
     * so a new one cannot forget, and only once the shift is certain - the
     * PMIX_NEW failure above leaves the block unclaimed and rescuable. The
     * host's own completion arrives with it already true. This is the
     * group family's spelling of the fence family's completion_fired. */
    blk->host_called = true;
    PMIX_THREADSHIFT(scd, _grpcbfunc);
}

/* Did any participant request fault-tolerant collective tracking via
 * PMIX_GROUP_FT_COLLECTIVE? When true, a construct completes on the surviving
 * membership if an expected member is lost before contributing. When false (the
 * default), the loss of a required member means the group cannot form as
 * requested and the construct is aborted instead. Only meaningful once the
 * block's info has been aggregated. */
static bool grp_ft_collective(grp_block_t *blk)
{
    size_t n;

    for (n = 0; n < blk->ninfo; n++) {
        if (PMIX_CHECK_KEY(&blk->info[n], PMIX_GROUP_FT_COLLECTIVE)) {
            return PMIX_INFO_TRUE(&blk->info[n]);
        }
    }
    return false;
}

/* Did any participant request termination notification via
 * PMIX_GROUP_NOTIFY_TERMINATION? The group's failure policy is chosen at
 * construct time, but the server holds no group state between operations, so
 * the client re-attaches the flag to the destruct request (see
 * PMIx_Group_destruct_nb). When true, a member lost before contributing to a
 * destruct is reported to the survivors via a synthesized
 * PMIX_GROUP_MEMBER_FAILED event and the destruct completes on the survivors
 * with success - the event serving in place of an error return. When false (the
 * default), the loss is recorded as a degraded local-collective status so the
 * teardown is reported as an error. Only meaningful once the block's info has
 * been aggregated. */
static bool grp_notify_termination(grp_block_t *blk)
{
    size_t n;

    for (n = 0; n < blk->ninfo; n++) {
        if (PMIX_CHECK_KEY(&blk->info[n], PMIX_GROUP_NOTIFY_TERMINATION)) {
            return PMIX_INFO_TRUE(&blk->info[n]);
        }
    }
    return false;
}

/* Completion callback for a server-issued PMIX_GROUP_CANCEL to the host. The
 * cancel is fire-and-forget from our side - our own local participants are
 * completed directly (see abort_construct), and the host's resulting abort of
 * the cross-server collective reaches the other servers through the normal
 * group release path - so here we need only honor the release contract. */
static void cancel_cbfunc(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                          void *cbdata, pmix_release_cbfunc_t release_fn,
                          void *release_cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, info, ninfo, cbdata);
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
}

/* Abort an in-flight group construct during its local phase, completing our own
 * local participants with the given status (PMIX_GROUP_CONSTRUCT_ABORT when a
 * required member was lost and fault-tolerant collective tracking was not
 * requested, PMIX_ERR_TIMEOUT when the local-phase timer expired). Each
 * participant's PMIx_Group_construct returns that status rather than silently
 * forming a reduced group; grpcbfunc consumes (releases) the block via its
 * threadshift, matching the survive path.
 *
 * If a host is present, also ask it to cancel the cross-server collective:
 * other servers may already have forwarded their local phase, leaving the
 * host's collective waiting for a contribution this server will never send. The
 * cancel unsticks the host, which aborts the collective on the remaining
 * servers through their own group releases. We deliberately complete our local
 * participants directly here rather than through that release - this block is
 * removed below, so the host's abort release is a no-op back on this server.
 *
 * Called only before the block is forwarded to the host (host_called is still
 * false), so no host completion can be in flight for it. */
static void abort_construct(grp_block_t *blk, pmix_status_t st)
{
    /* the local phase is ending - stop any pending local-phase timeout */
    if (blk->event_active) {
        pmix_event_del(&blk->ev);
        blk->event_active = false;
    }
    if (NULL != pmix_host_server.group) {
        pmix_host_server.group(PMIX_GROUP_CANCEL, blk->id, NULL, 0, NULL, 0,
                               cancel_cbfunc, NULL);
    }
    blk->host_called = true;
    grpcbfunc(st, NULL, 0, blk, NULL, NULL);
}

/* Local-phase timeout handler for a group construct. Armed (only when the
 * caller supplied PMIX_TIMEOUT) while we wait for all local participants to
 * contribute, and deleted the moment the local phase completes and the block is
 * forwarded to the host - so if it fires, the block has not been forwarded and
 * aborting it here cannot race a host completion. */
static void group_timeout(int sd, short args, void *cbdata)
{
    grp_block_t *blk = (grp_block_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.group_output,
                        "group construct timed out for %s", blk->id);
    blk->event_active = false;
    /* a block the host holds is the host's to time out - see the arming
     * site in pmix_server_group */
    if (blk->host_called) {
        return;
    }
    /* with a host, the block goes up as it stands, for the host to decide
     * (pmix_server_trk_expire); without one it fails here */
    if (PMIX_SUCCESS == grp_expire_block(blk)) {
        return;
    }
    abort_construct(blk, PMIX_ERR_TIMEOUT);
}

/* Hand a block still collecting to the host now - see pmix_server_trk_expire.
 * A follower's or bootstrap participant's block went up with its one call, so
 * only a block that collects can be expired. */
static pmix_status_t grp_expire_block(grp_block_t *blk)
{
    if (blk->host_called || blk->answered || blk->solo || blk->expired) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (NULL == pmix_host_server.group) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    if (blk->event_active) {
        pmix_event_del(&blk->ev);
        blk->event_active = false;
    }
    blk->expired = true;
    forward_to_host(blk);
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_grp_expire(pmix_group_operation_t op, const char *id)
{
    grp_block_t *blk;

    PMIX_LIST_FOREACH (blk, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (!blk->solo && NULL != blk->id && 0 == strcmp(id, blk->id) &&
            ((int) op == blk->grpop || (int) PMIX_GROUP_NONE == blk->grpop)) {
            return grp_expire_block(blk);
        }
    }
    return PMIX_ERR_NOT_FOUND;
}

/* Name this block's callers for the host - see pmix_server_set_participants().
 * They are spread across the block's trackers, one per call. A failure only
 * leaves the host without the list, which it has to cope with anyway: a server
 * before v7.0 never sends one. */
static void grp_set_participants(grp_block_t *blk, pmix_info_t **info, size_t *ninfo)
{
    grp_trk_t *trk;
    pmix_list_t **cbs;
    size_t n = 0;
    pmix_status_t rc;

    cbs = (pmix_list_t **) calloc(pmix_list_get_size(&blk->mbrs) + 1, sizeof(pmix_list_t *));
    if (NULL == cbs) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    PMIX_LIST_FOREACH (trk, &blk->mbrs, grp_trk_t) {
        cbs[n++] = &trk->local_cbs;
    }
    rc = pmix_server_set_participants(info, ninfo, cbs, n);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    free(cbs);
}

static pmix_status_t aggregate_info(grp_block_t *blk)
{
    grp_trk_t *trk;
    pmix_list_t ilist, nmlist, plist;
    size_t n, m, j, k, niptr;
    pmix_info_t *iptr;
    bool found, nmfound;
    pmix_info_caddy_t *icd;
    pmix_proclist_t *nm;
    pmix_proc_t *nmarray, *trkarray, *tmp;
    size_t nmsize, trksize, bt, bt2;
    pmix_status_t rc;

    // only keep unique entries
    PMIX_CONSTRUCT(&ilist, pmix_list_t);
    PMIX_CONSTRUCT(&plist, pmix_list_t);

    PMIX_LIST_FOREACH(trk, &blk->mbrs, grp_trk_t) {
        // aggregate procs
        for (n=0; n < trk->npcs; n++) {
            found = false;
            for (m=0; m < blk->npcs; m++) {
                if (PMIX_CHECK_PROCID(&trk->pcs[n], &blk->pcs[m])) {
                    found = true;
                    // preserve WILDCARD rank
                    if (PMIX_RANK_WILDCARD == trk->pcs[n].rank) {
                        blk->pcs[m].rank = PMIX_RANK_WILDCARD;
                    }
                    break;
                }
            }
            if (!found) {
                nm = PMIX_NEW(pmix_proclist_t);
                if (NULL == nm) {
                    rc = PMIX_ERR_NOMEM;
                    PMIX_ERROR_LOG(rc);
                    goto bailout;
                }
                memcpy(&nm->proc, &trk->pcs[n], sizeof(pmix_proc_t));
                pmix_list_append(&plist, &nm->super);
            }
        }
        // aggregate info structs
        for (n=0; n < trk->ninfo; n++) {
            found = false;
            for (m=0; m < blk->ninfo; m++) {
                // if the keys match, then aggregate the values
                if (PMIX_CHECK_KEY(&trk->info[n], blk->info[m].key)) {
                    // check a few critical keys
                    if (PMIX_CHECK_KEY(&blk->info[m], PMIX_GROUP_ADD_MEMBERS)) {
                        /* both of these were unpacked off the wire, so the
                         * key having matched says nothing about the union */
                        if (!pmix_server_valid_darray(&blk->info[m], PMIX_PROC, 1) ||
                            !pmix_server_valid_darray(&trk->info[n], PMIX_PROC, 1)) {
                            rc = PMIX_ERR_TYPE_MISMATCH;
                            PMIX_ERROR_LOG(rc);
                            goto bailout;
                        }
                        // aggregate the members
                        nmarray = (pmix_proc_t*)blk->info[m].value.data.darray->array;
                        nmsize = blk->info[m].value.data.darray->size;
                        trkarray = (pmix_proc_t*)trk->info[n].value.data.darray->array;
                        trksize = trk->info[n].value.data.darray->size;
                        PMIX_CONSTRUCT(&nmlist, pmix_list_t);
                        // sadly, an exhaustive search
                        for (k=0; k < trksize; k++) {
                            nmfound = false;
                            for (j=0; j < nmsize; j++) {
                                if (PMIX_CHECK_PROCID(&nmarray[j], &trkarray[k])) {
                                    // if the new one is rank=WILDCARD, then ensure
                                    // we keep it as wildcard
                                    if (PMIX_RANK_WILDCARD == trkarray[k].rank) {
                                        nmarray[j].rank = PMIX_RANK_WILDCARD;
                                    }
                                    nmfound = true;
                                    break;
                                }
                            }
                            if (!nmfound) {
                                nm = PMIX_NEW(pmix_proclist_t);
                                if (NULL == nm) {
                                    rc = PMIX_ERR_NOMEM;
                                    PMIX_ERROR_LOG(rc);
                                    PMIX_LIST_DESTRUCT(&nmlist);
                                    goto bailout;
                                }
                                memcpy(&nm->proc, &trkarray[k], sizeof(pmix_proc_t));
                                pmix_list_append(&nmlist, &nm->super);
                            }
                        }
                        // create the replacement array, if needed
                        if (0 < pmix_list_get_size(&nmlist)) {
                            bt = nmsize + pmix_list_get_size(&nmlist);
                            PMIX_PROC_CREATE(tmp, bt);
                            if (NULL == tmp) {
                                rc = PMIX_ERR_NOMEM;
                                PMIX_ERROR_LOG(rc);
                                PMIX_LIST_DESTRUCT(&nmlist);
                                goto bailout;
                            }
                            memcpy(tmp, nmarray, nmsize * sizeof(pmix_proc_t));
                            j = nmsize;
                            PMIX_LIST_FOREACH(nm, &nmlist, pmix_proclist_t) {
                                memcpy(&tmp[j], &nm->proc, sizeof(pmix_proc_t));
                                ++j;
                            }
                            PMIX_PROC_FREE(nmarray, nmsize);
                            blk->info[m].value.data.darray->array = tmp;
                            blk->info[m].value.data.darray->size = bt;
                        }
                        PMIX_LIST_DESTRUCT(&nmlist);

                    } else if (PMIX_CHECK_KEY(&blk->info[m], PMIX_GROUP_BOOTSTRAP)) {
                        // the numbers must match
                        rc = PMIx_Value_get_number(&blk->info[m].value, &bt, PMIX_SIZE);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_ERROR_LOG(rc);
                            goto bailout;
                        }
                        rc = PMIx_Value_get_number(&trk->info[n].value, &bt2, PMIX_SIZE);
                        if (PMIX_SUCCESS != rc) {
                            PMIX_ERROR_LOG(rc);
                            goto bailout;
                        }
                        if (bt != bt2) {
                            /* the participants disagree about how many procs
                             * are bootstrapping this group - the host cannot
                             * be told two different numbers */
                            rc = PMIX_ERR_BAD_PARAM;
                            PMIX_ERROR_LOG(rc);
                            goto bailout;
                        }
                    } else if (PMIX_CHECK_KEY(&blk->info[m], PMIX_PROC_INFO_ARRAY) ||
                               PMIX_CHECK_KEY(&blk->info[m], PMIX_GROUP_INFO)) {
                        // keep the duplicates
                        icd = PMIX_NEW(pmix_info_caddy_t);
                        if (NULL == icd) {
                            rc = PMIX_ERR_NOMEM;
                            PMIX_ERROR_LOG(rc);
                            goto bailout;
                        }
                        icd->info = &trk->info[n];
                        icd->ninfo = 1;
                        pmix_list_append(&ilist, &icd->super);
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                // add this one in
                icd = PMIX_NEW(pmix_info_caddy_t);
                if (NULL == icd) {
                    rc = PMIX_ERR_NOMEM;
                    PMIX_ERROR_LOG(rc);
                    goto bailout;
                }
                icd->info = &trk->info[n];
                icd->ninfo = 1;
                pmix_list_append(&ilist, &icd->super);
            }
        }
    }
    if (0 < pmix_list_get_size(&plist)) {
        m = blk->npcs + pmix_list_get_size(&plist);
        PMIX_PROC_CREATE(tmp, m);
        if (NULL == tmp) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            goto bailout;
        }
        if (NULL != blk->pcs) {
            memcpy(tmp, blk->pcs, blk->npcs * sizeof(pmix_proc_t));
        }
        n = blk->npcs;
        PMIX_LIST_FOREACH(nm, &plist, pmix_proclist_t) {
            memcpy(&tmp[n], &nm->proc, sizeof(pmix_proc_t));
            n++;
        }
        if (NULL != blk->pcs) {
            PMIX_PROC_FREE(blk->pcs, blk->npcs);
        }
        blk->pcs = tmp;
        blk->npcs = m;
    }
    if (0 < pmix_list_get_size(&ilist)) {
        niptr = blk->ninfo + pmix_list_get_size(&ilist);
        PMIX_INFO_CREATE(iptr, niptr);
        if (NULL == iptr) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            goto bailout;
        }
        for (n=0; n < blk->ninfo; n++) {
            PMIX_INFO_XFER(&iptr[n], &blk->info[n]);
        }
        n = blk->ninfo;
        PMIX_LIST_FOREACH(icd, &ilist, pmix_info_caddy_t) {
            PMIX_INFO_XFER(&iptr[n], icd->info);
            ++n;
        }
        PMIX_INFO_FREE(blk->info, blk->ninfo);
        blk->info = iptr;
        blk->ninfo = niptr;
        /* cleanup */
    }
    PMIX_LIST_DESTRUCT(&ilist);
    PMIX_LIST_DESTRUCT(&plist);
    return PMIX_SUCCESS;

bailout:
    /* both scratch lists have to come down on the error paths too - the
     * bootstrap-mismatch returns used to drop only ilist and leak every
     * proc entry accumulated in plist */
    PMIX_LIST_DESTRUCT(&ilist);
    PMIX_LIST_DESTRUCT(&plist);
    return rc;
}

/* ==================================================================
 * Invitation tracking
 *
 * An invitation used to be run entirely by the leader's client: it
 * expanded the membership, watched for responses, timed them out, and
 * announced the outcome. It cannot do the one thing that matters here -
 * assemble a member's contribution - because what a process has made
 * public is what it has *committed*, and only its server knows that.
 * So the whole operation runs here now, and each member's contribution
 * is built by that member's own server from its modex log.
 *
 * Everything below runs on the progress thread. Events are raised
 * through the internal path rather than the public PMIx_Notify_event,
 * which cannot be called from here - the same rule
 * notify_local_members_of_loss() follows. That is also why this has no
 * equivalent of the client's wake-then-announce split: there is nothing
 * to defer to another thread.
 * ================================================================== */

typedef struct {
    pmix_list_item_t super;
    char *grpid;
    pmix_proc_t leader;
    /* the leader's connection - its invitations go when it does */
    pmix_peer_t *leader_peer;
    /* proposed membership, wildcards already expanded */
    pmix_proc_t *members;
    size_t nmembers;
    /* responded[] is "accepted"; answered[] is "accepted, declined or
     * gone" - an invitation resolves when every invitee has answered,
     * and its outcome turns on who accepted */
    bool *responded;
    bool *answered;
    size_t nanswered;
    /* one PMIX_PROC_INFO_ARRAY per contributor: the leader's own if it
     * is a member, plus whatever each acceptance carried */
    pmix_info_t *endpts;
    size_t nendpts;
    pmix_event_t ev;
    bool timer_active;
    bool completed;
    bool optional;
    bool assignid;
    size_t ctxid;
    /* the directives of our context-ID request to the host. They must
     * outlive the request: a host is entitled to read them until it
     * calls back, and a host that thread-shifts reads them later - so
     * they go with the invitation, not with the call */
    pmix_info_t *ctxreq;
    size_t nctxreq;
    size_t obsid;
    bool have_obs;
    bool defunct;
} pmix_server_invite_t;

static void invcon(pmix_server_invite_t *p)
{
    p->grpid = NULL;
    PMIX_LOAD_PROCID(&p->leader, NULL, PMIX_RANK_UNDEF);
    p->leader_peer = NULL;
    p->members = NULL;
    p->nmembers = 0;
    p->responded = NULL;
    p->answered = NULL;
    p->nanswered = 0;
    p->endpts = NULL;
    p->nendpts = 0;
    p->timer_active = false;
    p->completed = false;
    p->optional = false;
    p->assignid = false;
    p->ctxid = SIZE_MAX;
    p->ctxreq = NULL;
    p->nctxreq = 0;
    p->obsid = SIZE_MAX;
    p->have_obs = false;
    p->defunct = false;
}
static void invdes(pmix_server_invite_t *p)
{
    if (p->timer_active) {
        pmix_event_del(&p->ev);
        p->timer_active = false;
    }
    if (NULL != p->grpid) {
        free(p->grpid);
    }
    if (NULL != p->leader_peer) {
        PMIX_RELEASE(p->leader_peer);
    }
    if (NULL != p->members) {
        PMIX_PROC_FREE(p->members, p->nmembers);
    }
    if (NULL != p->responded) {
        free(p->responded);
    }
    if (NULL != p->answered) {
        free(p->answered);
    }
    if (NULL != p->endpts) {
        /* allocated with nmembers+1 slots, filled to nendpts */
        PMIX_INFO_FREE(p->endpts, p->nmembers + 1);
    }
    if (NULL != p->ctxreq) {
        PMIX_INFO_FREE(p->ctxreq, p->nctxreq);
    }
}
static PMIX_CLASS_INSTANCE(pmix_server_invite_t,
                           pmix_list_item_t,
                           invcon, invdes);

static pmix_list_t pmix_server_invites;
static bool invites_initialized = false;

static void invites_init(void)
{
    if (!invites_initialized) {
        PMIX_CONSTRUCT(&pmix_server_invites, pmix_list_t);
        invites_initialized = true;
    }
}

/* Drop every invitation still in flight. PMIx_server_finalize destructs
 * grp_collectives and had no counterpart for this list, so an invitation
 * that had not resolved leaked - and, worse, survived into a subsequent
 * PMIx_server_init in the same process (the library supports that), where
 * find_invite() answered PMIX_ERR_EXISTS for a group id belonging to a
 * server generation that no longer exists. Any reference the event
 * registry still holds keeps its own object alive; what matters here is
 * that the list starts a new cycle empty. */
void pmix_server_grp_finalize(void)
{
    pmix_server_grpmbr_finalize();
    if (!invites_initialized) {
        return;
    }
    PMIX_LIST_DESTRUCT(&pmix_server_invites);
    invites_initialized = false;
}

static pmix_server_invite_t *find_invite(const char *grpid)
{
    pmix_server_invite_t *inv;

    if (!invites_initialized) {
        return NULL;
    }
    PMIX_LIST_FOREACH (inv, &pmix_server_invites, pmix_server_invite_t) {
        if (0 == strcmp(inv->grpid, grpid)) {
            return inv;
        }
    }
    return NULL;
}

/* Raise one event, from the progress thread, on behalf of the leader. The
 * leader's identity is added to the info, which may move it */
static void invite_raise(pmix_server_invite_t *inv, pmix_status_t code,
                         pmix_info_t **info, size_t *ninfo)
{
    pmix_status_t rc;

    /* the user and groups of the leader decide which members the event may
     * reach, here and on every node the host relays it to */
    rc = pmix_server_add_requester_id(inv->leader_peer, info, ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    /* we raised this for the leader, so it has to be posted up to the host
     * as well - the members are not all on this node */
    rc = pmix_server_notify_event_for_peer(inv->leader_peer, code, &inv->leader,
                                           PMIX_RANGE_CUSTOM, *info, *ninfo, NULL, NULL);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        PMIX_ERROR_LOG(rc);
    }
}

/* Aim an event at a set of procs. */
static pmix_status_t invite_range(pmix_info_t *dst, const pmix_proc_t *procs, size_t nprocs)
{
    (void) strncpy(dst->key, PMIX_EVENT_CUSTOM_RANGE, PMIX_MAX_KEYLEN);
    dst->value.type = PMIX_DATA_ARRAY;
    PMIX_DATA_ARRAY_CREATE(dst->value.data.darray, nprocs, PMIX_PROC);
    if (NULL == dst->value.data.darray || NULL == dst->value.data.darray->array) {
        return PMIX_ERR_NOMEM;
    }
    memcpy(dst->value.data.darray->array, procs, nprocs * sizeof(pmix_proc_t));
    return PMIX_SUCCESS;
}

/* Release callback for the observer registration. The registry holds a
 * reference on the invitation for as long as the observer is registered,
 * and discharges this when it is actually removed. */
static void invite_relcb(void *cbdata)
{
    pmix_server_invite_t *inv = (pmix_server_invite_t *) cbdata;

    PMIX_RELEASE(inv);
}

/* Retire the invitation: stop the clock, take the observer down, and drop
 * the list's reference.
 *
 * Deregistration threadshifts, so the observer can still fire after this
 * returns - an acceptance that was already on its way in when the last
 * awaited answer resolved the invitation arrives afterwards. The
 * invitation therefore cannot be freed here: it is kept alive by the
 * reference the registry holds until invite_relcb discharges it, and
 * ->defunct stops the late arrival from doing anything with it. Freeing it
 * here left every such event dereferencing freed memory, and re-entering
 * invite_complete() on it corrupted the notification chain the completion
 * had just been handed to - so the members were never told the group had
 * formed. */
static void invite_done(pmix_server_invite_t *inv)
{
    if (inv->defunct) {
        return;
    }
    inv->defunct = true;
    if (inv->have_obs && SIZE_MAX != inv->obsid) {
        pmix_event_deregister_observer(inv->obsid, NULL, NULL);
        inv->have_obs = false;
    }
    if (inv->timer_active) {
        pmix_event_del(&inv->ev);
        inv->timer_active = false;
    }
    pmix_list_remove_item(&pmix_server_invites, &inv->super);
    PMIX_RELEASE(inv);
}

/* Phase two: the membership is settled and the context ID, if one was
 * asked for, is in hand. Tell every member. */
static void invite_broadcast(pmix_server_invite_t *inv)
{
    pmix_proc_t *members = NULL;
    pmix_info_t *info = NULL;
    pmix_data_array_t darray;
    size_t i, k, nmembers = 0, ninfo, n;
    pmix_status_t rc;

    for (i = 0; i < inv->nmembers; i++) {
        if (inv->responded[i]) {
            ++nmembers;
        }
    }
    if (0 == nmembers) {
        /* nobody joined - there is no group to announce */
        invite_done(inv);
        return;
    }
    PMIX_PROC_CREATE(members, nmembers);
    if (NULL == members) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        invite_done(inv);
        return;
    }
    k = 0;
    for (i = 0; i < inv->nmembers; i++) {
        if (inv->responded[i]) {
            memcpy(&members[k], &inv->members[i], sizeof(pmix_proc_t));
            ++k;
        }
    }

    /* range + membership + group id, plus the context id when we have one,
     * plus each contributor's endpoint array */
    ninfo = 3 + inv->nendpts;
    if (SIZE_MAX != inv->ctxid) {
        ++ninfo;
    }
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_PROC_FREE(members, nmembers);
        invite_done(inv);
        return;
    }
    n = 0;
    /* the accepted membership - which always includes the leader, since a
     * process may not form a group it does not belong to */
    rc = invite_range(&info[n], members, nmembers);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_INFO_FREE(info, ninfo);
        PMIX_PROC_FREE(members, nmembers);
        invite_done(inv);
        return;
    }
    ++n;
    /* the membership itself, so every member learns who joined */
    PMIX_DATA_ARRAY_CONSTRUCT(&darray, nmembers, PMIX_PROC);
    if (NULL == darray.array) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_INFO_FREE(info, ninfo);
        PMIX_PROC_FREE(members, nmembers);
        invite_done(inv);
        return;
    }
    memcpy(darray.array, members, nmembers * sizeof(pmix_proc_t));
    PMIx_Info_load(&info[n], PMIX_GROUP_MEMBERSHIP, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    ++n;
    PMIX_INFO_LOAD(&info[n], PMIX_GROUP_ID, inv->grpid, PMIX_STRING);
    ++n;
    if (SIZE_MAX != inv->ctxid) {
        PMIX_INFO_LOAD(&info[n], PMIX_GROUP_CONTEXT_ID, &inv->ctxid, PMIX_SIZE);
        ++n;
    }
    for (i = 0; i < inv->nendpts; i++) {
        PMIX_INFO_XFER(&info[n], &inv->endpts[i]);
        ++n;
    }

    /* record it for our clients before they hear of it - see
     * pmix_server_grpmbr.c */
    rc = pmix_server_grp_record(inv->grpid, members, nmembers, inv->ctxid, false, true);
    if (PMIX_ERR_EXISTS == rc) {
        /* a group formed under this ID while the invitation was out, and
         * holds it here: the record said so. Abort for everyone who joined
         * rather than announce a second group under the one ID - info[0]
         * already ranges them */
        while (1 < ninfo) {
            --ninfo;
            PMIX_INFO_DESTRUCT(&info[ninfo]);
        }
        PMIX_INFO_LOAD(&info[1], PMIX_GROUP_ID, inv->grpid, PMIX_STRING);
        ninfo = 2;
        invite_raise(inv, PMIX_GROUP_CONSTRUCT_ABORT, &info, &ninfo);
        PMIX_INFO_FREE(info, ninfo);
        PMIX_PROC_FREE(members, nmembers);
        invite_done(inv);
        return;
    } else if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }

    invite_raise(inv, PMIX_GROUP_CONSTRUCT_COMPLETE, &info, &ninfo);

    PMIX_INFO_FREE(info, ninfo);
    PMIX_PROC_FREE(members, nmembers);
    invite_done(inv);
}

/* Carrier for getting the host's context-ID answer back onto the progress
 * thread. Everything invite_broadcast() goes on to do is progress-thread
 * state - it walks and unlinks pmix_server_invites, deletes the timer off
 * the progress thread's event base, and releases the invitation. */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_server_invite_t *inv;
    size_t ctxid;
    bool have_ctxid;
} invite_ctxid_caddy_t;
static PMIX_CLASS_INSTANCE(invite_ctxid_caddy_t,
                           pmix_object_t,
                           NULL, NULL);

static void invite_ctxid_shifted(int sd, short args, void *cbdata)
{
    invite_ctxid_caddy_t *cd = (invite_ctxid_caddy_t *) cbdata;
    pmix_server_invite_t *inv = cd->inv;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    if (cd->have_ctxid) {
        inv->ctxid = cd->ctxid;
    }
    PMIX_RELEASE(cd);
    /* announce with whatever we got - a group without an ID is still a
     * group, and the members are told which they have */
    invite_broadcast(inv);
    /* the reference taken across the host call */
    PMIX_RELEASE(inv);
}

/* The host's answer to our context-ID request. May arrive on the host's own
 * thread, so it does nothing here but read the answer out of an array that
 * does not outlive the call, and shift. */
static void invite_ctxid_cb(pmix_status_t status, pmix_info_t *info, size_t ninfo,
                            void *cbdata, pmix_release_cbfunc_t relfn, void *relcbdata)
{
    pmix_server_invite_t *inv = (pmix_server_invite_t *) cbdata;
    invite_ctxid_caddy_t *cd;
    pmix_status_t rc;
    size_t n, ctxid = SIZE_MAX;
    bool have_ctxid = false;

    if (PMIX_SUCCESS == status) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_CONTEXT_ID)) {
                rc = PMIx_Value_get_number(&info[n].value, &ctxid, PMIX_SIZE);
                if (PMIX_SUCCESS == rc) {
                    have_ctxid = true;
                } else {
                    PMIX_ERROR_LOG(rc);
                }
                break;
            }
        }
    }
    if (NULL != relfn) {
        relfn(relcbdata);
    }

    cd = PMIX_NEW(invite_ctxid_caddy_t);
    if (NULL == cd) {
        /* we cannot get back onto the progress thread, and touching the
         * invitation from here would corrupt the list it sits on. It is
         * left for the timeout, or for the shutdown teardown, to retire. */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    cd->inv = inv;
    cd->ctxid = ctxid;
    cd->have_ctxid = have_ctxid;
    PMIX_THREADSHIFT(cd, invite_ctxid_shifted);
}

/* Phase one: report the invitees that did not join, then either abort the
 * whole construct or go on to announce it. */
/* Tell every member the invitation is off, and retire it */
static void invite_abort(pmix_server_invite_t *inv)
{
    pmix_info_t *info = NULL;
    size_t ninfo = 2;
    pmix_status_t rc;

    inv->completed = true;
    if (inv->timer_active) {
        pmix_event_del(&inv->ev);
        inv->timer_active = false;
    }
    PMIX_INFO_CREATE(info, 2);
    if (NULL == info) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        invite_done(inv);
        return;
    }
    rc = invite_range(&info[0], inv->members, inv->nmembers);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_INFO_FREE(info, 2);
        invite_done(inv);
        return;
    }
    PMIX_INFO_LOAD(&info[1], PMIX_GROUP_ID, inv->grpid, PMIX_STRING);
    invite_raise(inv, PMIX_GROUP_CONSTRUCT_ABORT, &info, &ninfo);
    PMIX_INFO_FREE(info, ninfo);
    invite_done(inv);
}

/* An invitation's leader has gone - finalized, lost its connection, or
 * was deregistered by the host. Nothing is left to receive the outcome,
 * so each invitation it leads that has not resolved is aborted: the
 * members stop waiting and the ID is free again */
void pmix_server_grp_leader_departed(const pmix_peer_t *peer, const pmix_proc_t *proc)
{
    pmix_server_invite_t *inv, *next;

    if (!invites_initialized) {
        return;
    }
    PMIX_LIST_FOREACH_SAFE (inv, next, &pmix_server_invites, pmix_server_invite_t) {
        if (inv->completed || inv->defunct) {
            continue;
        }
        if ((NULL != peer && inv->leader_peer == peer) ||
            (NULL != proc && PMIX_CHECK_NSPACE_STRICT(proc->nspace, inv->leader.nspace) &&
             (PMIX_RANK_WILDCARD == proc->rank || proc->rank == inv->leader.rank))) {
            invite_abort(inv);
        }
    }
}

/* how many unresolved invitations a connection leads */
static size_t peer_invites(const pmix_peer_t *peer)
{
    pmix_server_invite_t *inv;
    size_t n = 0;

    PMIX_LIST_FOREACH (inv, &pmix_server_invites, pmix_server_invite_t) {
        if (inv->leader_peer == peer) {
            ++n;
        }
    }
    return n;
}

static void invite_complete(pmix_server_invite_t *inv)
{
    pmix_info_t *info = NULL;
    size_t i, nfailed = 0, ninfo;
    pmix_status_t rc;

    if (inv->completed) {
        return;
    }
    inv->completed = true;
    if (inv->timer_active) {
        pmix_event_del(&inv->ev);
        inv->timer_active = false;
    }

    for (i = 0; i < inv->nmembers; i++) {
        if (!inv->responded[i]) {
            ++nfailed;
        }
    }

    if (0 < nfailed && !inv->optional) {
        /* all-or-nothing, and somebody did not join: abort for everybody
         * that was invited, so those that accepted stop waiting */
        invite_abort(inv);
        return;
    }

    /* report each invitee that did not accept, to the leader alone */
    for (i = 0; i < inv->nmembers; i++) {
        if (inv->responded[i]) {
            continue;
        }
        PMIX_INFO_CREATE(info, 3);
        if (NULL == info) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            break;
        }
        rc = invite_range(&info[0], &inv->leader, 1);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(info, 3);
            break;
        }
        PMIX_INFO_LOAD(&info[1], PMIX_GROUP_ID, inv->grpid, PMIX_STRING);
        PMIX_INFO_LOAD(&info[2], PMIX_EVENT_AFFECTED_PROC, &inv->members[i], PMIX_PROC);
        ninfo = 3;
        invite_raise(inv, PMIX_GROUP_INVITE_FAILED, &info, &ninfo);
        PMIX_INFO_FREE(info, ninfo);
        info = NULL;
    }

    /* a context ID has to be asked of the host - there is no collective
     * here for it to answer */
    if (inv->assignid && NULL != pmix_host_server.job_control) {
        ninfo = 1;
        PMIX_INFO_CREATE(info, ninfo);
        if (NULL != info) {
            PMIX_INFO_LOAD(&info[0], PMIX_GROUP_ASSIGN_CONTEXT_ID, NULL, PMIX_BOOL);
            /* The directives are the host's to read until it calls back,
             * so they are parked on the invitation and freed with it -
             * never here. Freeing them as soon as the up-call returned
             * handed a thread-shifting host freed memory: PRRTE read the
             * directive after the free, no longer recognized a context-ID
             * request in it, and answered with no ID. */
            inv->ctxreq = info;
            inv->nctxreq = ninfo;
            /* the host holds this pointer until it calls back, and that
             * callback shifts before touching the invitation, so hold a
             * reference of our own across the whole excursion - which
             * also keeps the directives alive for exactly that long */
            PMIX_RETAIN(inv);
            rc = pmix_host_server.job_control(&inv->leader, NULL, 0, inv->ctxreq,
                                              inv->nctxreq, invite_ctxid_cb, (void *) inv);
            if (PMIX_SUCCESS == rc) {
                /* invite_ctxid_cb will announce */
                return;
            }
            /* no callback is coming - PMIX_OPERATION_SUCCEEDED says the host
             * finished without one, and an error says it never started */
            PMIX_RELEASE(inv);
        }
    }
    invite_broadcast(inv);
}

static void invite_timeout(int sd, short args, void *cbdata)
{
    pmix_server_invite_t *inv = (pmix_server_invite_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    inv->timer_active = false;
    /* whoever has not answered by now is not going to */
    invite_complete(inv);
}

/* Exactly this process: a wildcard nspace or rank names nobody in
 * particular, so PMIX_CHECK_PROCID's leniency is wrong here */
static bool same_proc(const pmix_proc_t *a, const pmix_proc_t *b)
{
    return (0 == strncmp(a->nspace, b->nspace, PMIX_MAX_NSLEN) && a->rank == b->rank);
}

/* Is this contribution the responder's own? Each one names its
 * contributor in its first entry, and every member stores the values
 * under that name - so a contribution naming anyone else is refused */
static bool own_contribution(const pmix_info_t *contrib, const pmix_proc_t *responder)
{
    const pmix_info_t *iptr;

    if (PMIX_DATA_ARRAY != contrib->value.type || NULL == contrib->value.data.darray ||
        PMIX_INFO != contrib->value.data.darray->type ||
        NULL == contrib->value.data.darray->array ||
        0 == contrib->value.data.darray->size) {
        return false;
    }
    iptr = (const pmix_info_t *) contrib->value.data.darray->array;
    return (PMIX_CHECK_KEY(&iptr[0], PMIX_PROCID) && PMIX_PROC == iptr[0].value.type &&
            NULL != iptr[0].value.data.proc && same_proc(iptr[0].value.data.proc, responder));
}

/* A response to an invitation, or the loss of an invitee.
 *
 * An answer counts only if it names this invitation's group and comes from
 * one of its members - its source is the member, set by that member's
 * server. A termination names the departed proc in
 * PMIX_EVENT_AFFECTED_PROC, and counts only if it was raised by that proc's
 * host on its behalf (the proc is the source) or by this server. */
static void invite_observer(pmix_status_t status, const pmix_proc_t *source,
                            const pmix_info_t info[], size_t ninfo,
                            const pmix_proc_t *affected, size_t naffected,
                            void *cbobject)
{
    pmix_server_invite_t *inv = (pmix_server_invite_t *) cbobject;
    const pmix_proc_t *responder = source;
    const char *grpid = NULL;
    size_t n, i;

    PMIX_HIDE_UNUSED_PARAMS(affected, naffected);

    /* an answer that was already in flight when the invitation resolved
     * arrives after invite_done() has retired it - there is nothing left
     * for it to count */
    if (inv->completed || inv->defunct || NULL == source) {
        return;
    }
    if (PMIX_PROC_TERMINATED == status) {
        responder = NULL;
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_EVENT_AFFECTED_PROC) &&
                PMIX_PROC == info[n].value.type &&
                NULL != info[n].value.data.proc) {
                responder = info[n].value.data.proc;
                break;
            }
        }
        if (NULL == responder ||
            !(same_proc(source, responder) || same_proc(source, &pmix_globals.myid))) {
            return;
        }
    } else {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ID) &&
                PMIX_STRING == info[n].value.type) {
                grpid = info[n].value.data.string;
                break;
            }
        }
        if (NULL == grpid || 0 != strcmp(grpid, inv->grpid)) {
            return;
        }
    }

    for (i = 0; i < inv->nmembers; i++) {
        if (!same_proc(responder, &inv->members[i])) {
            continue;
        }
        if (inv->answered[i]) {
            return; /* already counted */
        }
        inv->answered[i] = true;
        ++inv->nanswered;
        if (PMIX_GROUP_INVITE_ACCEPTED == status) {
            inv->responded[i] = true;
            /* keep the contribution the acceptance carried - the
             * accepting member's own server built it from that member's
             * committed data, and it must name that member */
            for (n = 0; n < ninfo; n++) {
                if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY) &&
                    inv->nendpts <= inv->nmembers &&
                    own_contribution(&info[n], responder)) {
                    PMIX_INFO_XFER(&inv->endpts[inv->nendpts], (pmix_info_t *) &info[n]);
                    ++inv->nendpts;
                }
            }
        }
        break;
    }

    if (inv->nanswered == inv->nmembers) {
        invite_complete(inv);
    }
}

/* Record the observer's id so invite_done() can deregister it - without it
 * the invitation leaves its observer behind on every completion, matching
 * nothing forever.
 *
 * The registration completes asynchronously, so this holds a reference on
 * the invitation for the duration: an invitation that resolves before the
 * registration is acknowledged would otherwise be released underneath this
 * callback, and the id written into freed memory. */
static void invite_obs_registered(pmix_status_t status, size_t ref, void *cbdata)
{
    pmix_server_invite_t *inv = (pmix_server_invite_t *) cbdata;

    if (PMIX_SUCCESS == status) {
        inv->obsid = ref;
        inv->have_obs = true;
        /* the invitation can resolve in the window between the observer
         * being placed on the list and this ack arriving - invite_done()
         * could not name the observer then, so take it down now */
        if (inv->defunct) {
            pmix_event_deregister_observer(inv->obsid, NULL, NULL);
            inv->have_obs = false;
        }
    }
    PMIX_RELEASE(inv);
}

/* An invitation, arriving as PMIX_GROUP_INVITE_CMD.
 *
 * The leader used to run this itself. It now hands us the membership and
 * we run it: expand the membership, seed the leader's own contribution
 * from its modex log, watch for the answers, and announce the outcome.
 * The leader learns of it the same way every other member does - from the
 * completion event. */
pmix_status_t pmix_server_group_invite(pmix_server_caddy_t *cd,
                                       pmix_buffer_t *buf,
                                       pmix_op_cbfunc_t cbfunc)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_status_t codes[] = {
        PMIX_GROUP_INVITE_ACCEPTED,
        PMIX_GROUP_INVITE_DECLINED,
        PMIX_PROC_TERMINATED
    };
    char *grpid = NULL;
    pmix_proc_t *procs = NULL;
    size_t nprocs = 0, n, i, k, nranks;
    pmix_rank_t *ranks = NULL;
    uint32_t timeout = 0;
    bool optional = false, assignid = false, haveendpts = false;
    pmix_server_invite_t *inv = NULL;
    pmix_info_t *info = NULL;
    size_t ninfo = 3;
    struct timeval tv;
    pmix_namespace_t *nptr, *ns;

    pmix_output_verbose(2, pmix_server_globals.group_output,
                        "recvd group invite from %s", PMIX_PEER_PRINT(cd->peer));

    invites_init();

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &grpid, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    /* an empty string unpacks to NULL with success, and find_invite and
     * the strdup below both use the id as a string - the same screen
     * pmix_server_group and pmix_server_group_join apply */
    if (NULL == grpid) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    /* this count sizes an allocation and then indexes it, and it came off
     * the wire - the same screen every other handler here applies */
    cnt = nprocs;
    if (nprocs < 1 || !pmix_bfrop_count_fits(buf, nprocs, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    PMIX_PROC_CREATE(procs, nprocs);
    if (NULL == procs) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    cnt = nprocs;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, procs, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    /* each member names a job, and a rank in it or PMIX_RANK_WILDCARD. An
     * empty namespace, or any other special rank, is refused: the
     * membership is counted proc by proc, and every event the invitation
     * raises is aimed at it */
    for (n = 0; n < nprocs; n++) {
        if (PMIx_Nspace_invalid(procs[n].nspace) ||
            (PMIX_RANK_WILDCARD != procs[n].rank && !PMIX_RANK_IS_VALID(procs[n].rank))) {
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &timeout, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &optional, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &assignid, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }

    /* a connection may lead only so many invitations at once */
    if (0 < pmix_server_globals.max_invites_per_peer &&
        peer_invites(cd->peer) >= pmix_server_globals.max_invites_per_peer) {
        rc = PMIX_ERR_OUT_OF_RESOURCE;
        goto done;
    }

    /* an invitation already out under this ID, or a group this server
     * holds under it - which keeps its ID until it is destructed - is
     * refused before anyone is invited, as is an ID that names a job this
     * server knows */
    if (NULL != find_invite(grpid) || NULL != pmix_server_grp_find(grpid) ||
        pmix_server_grp_id_is_nspace(grpid)) {
        rc = PMIX_ERR_EXISTS;
        goto done;
    }

    inv = PMIX_NEW(pmix_server_invite_t);
    if (NULL == inv) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    inv->grpid = strdup(grpid);
    if (NULL == inv->grpid) {
        /* find_invite strcmp's this against every invitation on the list,
         * and it is loaded as a PMIX_STRING into three separate events */
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    PMIX_LOAD_PROCID(&inv->leader, cd->peer->info->pname.nspace, cd->peer->info->pname.rank);
    PMIX_RETAIN(cd->peer);
    inv->leader_peer = cd->peer;
    inv->optional = optional;
    inv->assignid = assignid;

    /* expand any wildcard rank into the namespace's concrete ranks - the
     * accounting below is by identity, so a wildcard cannot be matched
     * against an answer */
    inv->nmembers = 0;
    for (n = 0; n < nprocs; n++) {
        if (PMIX_RANK_WILDCARD == procs[n].rank) {
            /* the iterator may not be cleared inside the loop - the step
             * expression reads its next pointer, so a NULL assigned in the
             * body is dereferenced on the way to the following entry */
            nptr = NULL;
            PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                if (PMIX_CHECK_NSPACE_STRICT(ns->nspace, procs[n].nspace)) {
                    nptr = ns;
                    break;
                }
            }
            if (NULL == nptr || 0 == nptr->nprocs) {
                /* we cannot name the members of a namespace we do not know */
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_ERROR_LOG(rc);
                goto done;
            }
            /* its ranks need not be 0 through its size less one - a job
             * that shrank keeps the numbers of the ranks that remain */
            rc = pmix_server_job_ranks(nptr, &ranks, &nranks);
            if (PMIX_SUCCESS != rc) {
                goto done;
            }
            free(ranks);
            ranks = NULL;
            inv->nmembers += nranks;
        } else {
            ++inv->nmembers;
        }
    }
    PMIX_PROC_CREATE(inv->members, inv->nmembers);
    if (NULL == inv->members) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    i = 0;
    for (n = 0; n < nprocs; n++) {
        if (PMIX_RANK_WILDCARD == procs[n].rank) {
            nptr = NULL;
            PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                if (PMIX_CHECK_NSPACE_STRICT(ns->nspace, procs[n].nspace)) {
                    nptr = ns;
                    break;
                }
            }
            if (NULL == nptr) {
                rc = PMIX_ERR_BAD_PARAM;
                goto done;
            }
            rc = pmix_server_job_ranks(nptr, &ranks, &nranks);
            if (PMIX_SUCCESS != rc) {
                goto done;
            }
            for (k = 0; k < nranks && i < inv->nmembers; k++) {
                PMIX_LOAD_PROCID(&inv->members[i], procs[n].nspace, ranks[k]);
                ++i;
            }
            free(ranks);
            ranks = NULL;
        } else {
            memcpy(&inv->members[i], &procs[n], sizeof(pmix_proc_t));
            ++i;
        }
    }
    /* A proc named twice - by rank and by its job's wildcard, or by the
     * same rank twice - is one member. Each answer is counted against the
     * first entry that names its sender, so a second entry would never be
     * answered and the invitation would never resolve. The group is
     * recorded sorted (invite_broadcast), so sorting here changes nothing
     * a member sees */
    qsort(inv->members, inv->nmembers, sizeof(pmix_proc_t), pmix_util_compare_proc);
    for (n = 1, i = 1; n < inv->nmembers; n++) {
        if (!same_proc(&inv->members[n], &inv->members[i - 1])) {
            if (i != n) {
                memcpy(&inv->members[i], &inv->members[n], sizeof(pmix_proc_t));
            }
            ++i;
        }
    }
    inv->nmembers = i;
    inv->responded = (bool *) pmix_calloc(inv->nmembers, sizeof(bool));
    inv->answered = (bool *) pmix_calloc(inv->nmembers, sizeof(bool));
    /* every member may contribute, and the leader need not be among them */
    PMIX_INFO_CREATE(inv->endpts, inv->nmembers + 1);
    if (NULL == inv->responded || NULL == inv->answered || NULL == inv->endpts) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }

    /* The leader answers for itself and contributes its own committed data.
     *
     * A process may not form a group it does not belong to, so a membership
     * that does not name the requestor is refused rather than run. This is
     * the diagnostic openpmix#3850 asked for: nothing enforced the rule, and
     * the resulting failure is very hard to chase down from the outside -
     * the leader simply waits out a completion event addressed to a group it
     * is not in, with nothing reported. Refusing the request names the
     * mistake at the point it is made. */
    for (i = 0; i < inv->nmembers; i++) {
        if (same_proc(&inv->leader, &inv->members[i])) {
            break;
        }
    }
    if (i >= inv->nmembers) {
        /* the client screens this too, with the same status - this is the
         * backstop for a request that reached us anyway */
        rc = PMIX_ERR_NOT_A_MEMBER;
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    inv->answered[i] = true;
    inv->responded[i] = true;
    ++inv->nanswered;
    rc = pmix_server_build_proc_info(cd->peer->info, true,
                                     &inv->endpts[inv->nendpts], &haveendpts);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    if (haveendpts) {
        ++inv->nendpts;
    }

    pmix_list_append(&pmix_server_invites, &inv->super);

    /* Arm the timeout before the observer, so every path that can resolve
     * the invitation is downstream of it and therefore cancels it. */
    if (0 < timeout) {
        pmix_event_assign(&inv->ev, pmix_globals.evbase, -1, 0, invite_timeout, (void *) inv);
        inv->timer_active = true;
        tv.tv_sec = timeout;
        tv.tv_usec = 0;
        PMIX_POST_OBJECT(inv);
        pmix_event_add(&inv->ev, &tv);
    }

    /* One reference for the registry, which outlives the invitation itself
     * (see invite_done), and one for the registration callback, which holds
     * it until it reports the id */
    PMIX_RETAIN(inv);
    PMIX_RETAIN(inv);
    rc = pmix_event_register_observer("pmix-server-group-invite", codes,
                                      sizeof(codes) / sizeof(pmix_status_t),
                                      invite_observer, inv, invite_relcb,
                                      invite_obs_registered, inv);
    if (PMIX_SUCCESS != rc) {
        /* nothing was registered and no callback is coming, so both
         * references come back here */
        PMIX_RELEASE(inv);
        PMIX_RELEASE(inv);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        invite_done(inv);
        inv = NULL;
        goto done;
    }

    /* From here on the invitation is on pmix_server_invites and carries a
     * live observer, so a failure has to retire it rather than drop the
     * list's reference at the "never got as far as the list" label below.
     * Left on the list it answers nobody, refuses the group id with
     * PMIX_ERR_EXISTS for the life of the server, and - with no timeout
     * armed - never comes off again. */
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        rc = PMIX_ERR_NOMEM;
        invite_done(inv);
        inv = NULL;
        goto done;
    }
    rc = invite_range(&info[0], inv->members, inv->nmembers);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        invite_done(inv);
        inv = NULL;
        goto done;
    }
    /* only non-default handlers are interested */
    PMIX_INFO_LOAD(&info[1], PMIX_EVENT_NON_DEFAULT, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_GROUP_ID, inv->grpid, PMIX_STRING);
    invite_raise(inv, PMIX_GROUP_INVITED, &info, &ninfo);
    rc = PMIX_SUCCESS;

    /* a single-member invitation is already resolved */
    if (inv->nanswered == inv->nmembers) {
        invite_complete(inv);
    }
    inv = NULL;

done:
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    if (NULL != inv) {
        /* never got as far as the list */
        PMIX_RELEASE(inv);
    }
    if (NULL != procs) {
        PMIX_PROC_FREE(procs, nprocs);
    }
    if (NULL != grpid) {
        free(grpid);
    }
    if (NULL != cbfunc) {
        cbfunc(rc, cd);
    }
    return PMIX_SUCCESS;
}

/* A client's response to an invitation, arriving as PMIX_GROUP_JOIN_CMD.
 *
 * The client used to raise this event itself, attaching its endpoint data
 * from its own store. It cannot do that correctly: what a process has made
 * public is what it has *committed*, and only its server knows that - the
 * client's store holds everything it ever put, committed or not, plus
 * whatever arrived by other routes. So the response comes here instead, we
 * attach the contribution from the rank's modex log, and we raise the event
 * naming the client as its source. The leader receives exactly the event it
 * received before.
 *
 * Called from the switchyard, so we are on the progress thread and can
 * access global data - and the notification goes out through the internal
 * path rather than the public PMIx_Notify_event, which cannot be called
 * from here - the same rule notify_local_members_of_loss() follows. */
pmix_status_t pmix_server_group_join(pmix_server_caddy_t *cd,
                                     pmix_buffer_t *buf,
                                     pmix_op_cbfunc_t cbfunc)
{
    int32_t cnt;
    pmix_status_t rc, code;
    char *grpid = NULL;
    pmix_proc_t leader, source;
    bool haveleader = false, haveendpts = false;
    pmix_data_range_t range;
    pmix_info_t *info = NULL, endpts;
    size_t ninfo = 0, n;

    pmix_output_verbose(2, pmix_server_globals.group_output,
                        "recvd group join from %s", PMIX_PEER_PRINT(cd->peer));

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &grpid, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    if (NULL == grpid) {
        /* an answer has to say which invitation it answers */
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &code, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &haveleader, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    if (haveleader) {
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &leader, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }
    /* the client's word about which code it sent is not ours to assume */
    if (PMIX_GROUP_INVITE_ACCEPTED != code && PMIX_GROUP_INVITE_DECLINED != code) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto done;
    }

    /* an acceptance carries this process's committed data; a decline
     * joins nothing and contributes nothing */
    if (PMIX_GROUP_INVITE_ACCEPTED == code) {
        rc = pmix_server_build_proc_info(cd->peer->info, true, &endpts, &haveendpts);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto done;
        }
    }

    /* aim it at the leader alone, exactly as the client did, and name the
     * group it answers - the leader's server counts an answer only toward
     * the invitation for that group */
    n = 1;
    if (haveleader) {
        range = PMIX_RANGE_CUSTOM;
        ++n;
    } else {
        range = PMIX_RANGE_SESSION;
    }
    if (haveendpts) {
        ++n;
    }
    PMIX_INFO_CREATE(info, n);
    if (NULL == info) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    ninfo = n;
    n = 0;
    PMIX_INFO_LOAD(&info[n], PMIX_GROUP_ID, grpid, PMIX_STRING);
    ++n;
    if (haveleader) {
        PMIX_INFO_LOAD(&info[n], PMIX_EVENT_CUSTOM_RANGE, &leader, PMIX_PROC);
        ++n;
    }
    if (haveendpts) {
        PMIX_INFO_XFER(&info[n], &endpts);
    }

    PMIX_LOAD_PROCID(&source, cd->peer->info->pname.nspace, cd->peer->info->pname.rank);
    /* the user and groups of the client that answered go with it */
    rc = pmix_server_add_requester_id(cd->peer, &info, &ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto done;
    }
    /* raised for our client, and the leader is very likely on another
     * node, so it has to go up to the host */
    rc = pmix_server_notify_event_for_peer(cd->peer, code, &source, range, info, ninfo, NULL,
                                           NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }

done:
    if (haveendpts) {
        PMIX_INFO_DESTRUCT(&endpts);
    }
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    if (NULL != grpid) {
        free(grpid);
    }
    /* the client is waiting on a status either way */
    if (NULL != cbfunc) {
        cbfunc(rc, cd);
    }
    return PMIX_SUCCESS;
}

/* Make a participant's PMIX_GROUP_INFO lead with the proc that sent it,
 * as the name its values are stored under. A client from v6.0 on puts its
 * own name first unless the caller already put a proc there; one before
 * that sends the caller's array as given and left the server to name the
 * sender. Either way the name used is the one this server knows the
 * sender by: a leading PMIX_PROCID is replaced, and one is added where
 * there is none. */
static pmix_status_t set_contributor(pmix_info_t *grpinfo, const pmix_proc_t *sender)
{
    pmix_data_array_t *darray;
    pmix_info_t *arr, *newarr;
    size_t m, sz;

    if (PMIX_DATA_ARRAY != grpinfo->value.type ||
        NULL == (darray = grpinfo->value.data.darray) ||
        PMIX_INFO != darray->type) {
        return PMIX_ERR_BAD_PARAM;
    }
    arr = (pmix_info_t *) darray->array;
    sz = (NULL == arr) ? 0 : darray->size;
    if (0 < sz && PMIX_CHECK_KEY(&arr[0], PMIX_PROCID)) {
        PMIX_VALUE_DESTRUCT(&arr[0].value);
        return PMIx_Value_load(&arr[0].value, sender, PMIX_PROC);
    }
    PMIX_INFO_CREATE(newarr, sz + 1);
    if (NULL == newarr) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_INFO_LOAD(&newarr[0], PMIX_PROCID, sender, PMIX_PROC);
    for (m = 0; m < sz; m++) {
        PMIX_INFO_XFER(&newarr[m + 1], &arr[m]);
    }
    if (NULL != arr) {
        PMIX_INFO_FREE(arr, darray->size);
    }
    darray->array = newarr;
    darray->size = sz + 1;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_group(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                pmix_group_operation_t op)
{
    pmix_peer_t *peer = (pmix_peer_t *) cd->peer;
    int32_t cnt;
    pmix_status_t rc;
    char *grpid = NULL;
    pmix_proc_t *procs = NULL;
    pmix_info_t *info = NULL;
    /* ninf is initialized because a peer whose message is short or malformed
     * can have the unpack below report success without writing it - the count
     * it found was zero - and ninf then sizes an allocation and indexes it */
    size_t n, ninfo = 0, ninf = 0, nprocs = 0, ncontrib = 0;
    bool haveendpts = false;
    grp_block_t *blk;
    grp_trk_t *trk;
    bool bootstrap = false;
    pmix_proc_t self;
    bool follower = false;
    bool addmembers = false;
    bool havenotterm = false;
    pmix_group_t *grp = NULL;
    uint32_t tmo = 0;

    pmix_output_verbose(2, pmix_server_globals.group_output,
                        "recvd grpconstruct cmd from %s",
                        PMIX_PEER_PRINT(cd->peer));

    /* check if our host supports group operations */
    if (NULL == pmix_host_server.group) {
        /* cannot support it */
        return PMIX_ERR_NOT_SUPPORTED;
    }

    if (PMIX_SERVER_MAX_GROUP_CALLS <= peer_group_calls(peer)) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }

    /* unpack the group ID */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &grpid, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* A zero-length string unpacks to NULL and reports success - that is
     * how the string unpacker spells "empty" - and every use of the group
     * id from here down is a bare strcmp or strdup against it. So a client
     * calling PMIx_Group_construct("") took the server's progress thread
     * down, and with it every client on this node. The client library
     * screens only a NULL pointer, which an empty string is not. */
    if (NULL == grpid) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* unpack the number of procs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* the buffer must hold that many packed procs before the count
     * sizes an allocation. The memcpy in get_tracker and the
     * PMIX_PROC_FREE below walk this size_t */
    cnt = nprocs;
    if (!pmix_bfrop_count_fits(buf, nprocs, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        nprocs = 0;
        goto error;
    }
    if (0 < nprocs) {
        PMIX_PROC_CREATE(procs, nprocs);
        if (NULL == procs) {
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
        cnt = nprocs;
        PMIX_BFROPS_UNPACK(rc, peer, buf, procs, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
    } else {
        // if no procs were given, then this must be a follower
        follower = true;
    }

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninf, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* the status slot is seeded at info[ninf] before anything is
     * unpacked, and the directive scan below walks this size_t - so
     * check the count here */
    cnt = ninf;
    if (!pmix_bfrop_count_fits(buf, ninf, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* Three slots beyond what the client sent: the status seed, this
     * process's own contribution, which this server now builds rather
     * than taking from the client - see below - and, for a destruct, the
     * failure policy the group was constructed with. */
    ninfo = ninf + 3;
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        ninfo = 0;
        goto error;
    }
    if (0 < ninf) {
        cnt = ninf;
        PMIX_BFROPS_UNPACK(rc, peer, buf, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
    }
    /* An older client sends its own puts as a PMIX_PROC_INFO_ARRAY. We no
     * longer take them: what a process has made public is what it
     * committed, and this server has that on the rank's modex log, which
     * also keeps anything the client never committed out of the exchange.
     * Drop theirs, closing the gap so the array stays contiguous. A group
     * operation is made for all of its members, not for one requester,
     * so any identity a member sent is dropped too, and so is a
     * collective status, which is ours to seed below
     * (pmix_server_is_collective_key). */
    ncontrib = 0;
    PMIX_LOAD_PROCID(&self, peer->info->pname.nspace, peer->info->pname.rank);
    for (n = 0; n < ninf; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_PROC_INFO_ARRAY) ||
            pmix_server_is_collective_key(info[n].key)) {
            PMIX_INFO_DESTRUCT(&info[n]);
            continue;
        }
        /* group info is stored, at every member, under the proc its
         * first entry names - and that is the sender, whatever the
         * array says */
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_INFO)) {
            rc = set_contributor(&info[n], &self);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto error;
            }
        }
        if (ncontrib != n) {
            PMIX_INFO_XFER(&info[ncontrib], &info[n]);
            PMIX_INFO_DESTRUCT(&info[n]);
        }
        ++ncontrib;
    }
    /* this process's own contribution, built from what it has committed.
     * The group paths carry the scope the values are to be stored at, so
     * unlike connect this array leads with PMIX_PROCID *and*
     * PMIX_DATA_SCOPE - the shape store_endpts() and the
     * PMIX_GROUP_ENDPT_DATA handler both parse. */
    rc = pmix_server_build_proc_info(peer->info, true, &info[ncontrib], &haveendpts);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    if (haveendpts) {
        ++ncontrib;
    }
    /* store default response */
    rc = PMIX_SUCCESS;
    PMIX_INFO_LOAD(&info[ncontrib], PMIX_LOCAL_COLLECTIVE_STATUS, &rc, PMIX_STATUS);
    ninfo = ncontrib + 1;
    /* check directives. Note that PMIX_GROUP_ASSIGN_CONTEXT_ID is not one of
     * them: it travels to the host inside trk->info and is answered there, so
     * there is nothing for this layer to do with it. */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_BOOTSTRAP)) {
            // we don't care what the number is, we only care that
            // bootstrap is being given
            bootstrap = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_ADD_MEMBERS)) {
            addmembers = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_GROUP_NOTIFY_TERMINATION)) {
            havenotterm = true;

        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
            // bound how long we wait for all local participants to contribute
            /* A value that will not convert is reported, not dropped:
             * swallowing it gives the caller an unbounded wait produced by
             * the very directive meant to prevent one, with nothing said
             * anywhere. The fence and connect families reject it too. */
            rc = PMIx_Value_get_number(&info[n].value, &tmo, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                goto error;
            }
        }
    }

    /* A construct of an ID this server holds a group for is refused before
     * the host runs it: the ID is in use until the group is destructed, and
     * forming it again would take over the record of the group that is. A
     * follower's contribution names no procs and joins a construct another
     * participant started, and an "add members" construct lists only some
     * of its participants, so neither is screened here - should the host
     * complete such a construct over an ID still held, the record refuses
     * it (pmix_server_grp_record). That a group ID is unique across the
     * system is the host's to ensure */
    if (PMIX_GROUP_CONSTRUCT == op && !follower && !addmembers &&
        NULL != pmix_server_grp_find(grpid)) {
        rc = PMIX_ERR_EXISTS;
        goto error;
    }
    /* Nor may any construct - a follower's or an "add members" one
     * included - take an ID that names a job this server knows: a group
     * and a job would then answer to one name. The host is still to
     * ensure it of the jobs this server does not know */
    if (PMIX_GROUP_CONSTRUCT == op && pmix_server_grp_id_is_nspace(grpid)) {
        rc = PMIX_ERR_EXISTS;
        goto error;
    }

    /* The group's members, as this server holds them - see
     * pmix_server_grpmbr.c. A destruct of a group held here runs over its
     * recorded members, whatever procs the client named, and only a member
     * may ask for it: a client naming a list of its own - itself alone, say
     * - must not end a group it is not in, nor end one for the members it
     * left out, and every member's server holds the same record, so all
     * hand the host the same list. A client of v7.0 on names no procs and
     * relies on this; one of an earlier release names a list that may be
     * stale, which this also cures. The failure policy is the group's
     * unless the destruct gives its own. Otherwise a participant may be
     * named as a group - except in an "add members" or bootstrap
     * construct, which lists only some of its participants, or by a
     * follower, which lists none */
    if (PMIX_GROUP_DESTRUCT == op) {
        grp = pmix_server_grp_find(grpid);
        if (NULL != grp && 0 == grp->nmbrs) {
            grp = NULL;
        }
    }
    if (PMIX_GROUP_DESTRUCT == op && NULL == grp && 0 == nprocs) {
        rc = PMIX_ERR_NOT_FOUND;
        goto error;
    } else if (NULL != grp) {
        if (NULL != procs) {
            PMIX_PROC_FREE(procs, nprocs);
            procs = NULL;
        }
        PMIX_PROC_CREATE(procs, grp->nmbrs);
        if (NULL == procs) {
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
        memcpy(procs, grp->members, grp->nmbrs * sizeof(pmix_proc_t));
        nprocs = grp->nmbrs;
        follower = false;
        if (grp->notterm && !havenotterm) {
            PMIX_INFO_LOAD(&info[ninfo], PMIX_GROUP_NOTIFY_TERMINATION, NULL, PMIX_BOOL);
            ++ninfo;
        }
    } else if (!follower && !bootstrap) {
        /* a group named among the participants - or, for "add members",
         * among the leaders - stands for its members, here and at the
         * host */
        rc = pmix_server_grp_expand_procs(&procs, &nprocs);
        if (PMIX_SUCCESS != rc) {
            goto error;
        }
    }
    /* the requester must be one of the participants - of a destruct of a
     * group held here, one of its recorded members, whatever directives
     * came with it. The client library checks this too, except when it
     * relies on us for its groups.
     *
     * That holds for a leader of a bootstrap or "add members" construct as
     * well. Those name only some of the participants, but the ones they
     * name include the caller: a bootstrap leader names itself, and an
     * "add members" leader names the leaders. Only a follower, which names
     * nobody, is exempt. Without this a leader could name another process
     * as itself, and the host - handed the procs as named - had nothing
     * but PMIX_LOCAL_PARTICIPANTS to tell it otherwise. A bootstrap
     * leader's procs go to the host unexpanded, so a group named among
     * them is expanded here for the check alone, and only when the caller
     * is not named outright */
    if (NULL != grp || !follower) {
        bool named = pmix_server_grp_is_participant(peer, procs, nprocs);

        if (!named && NULL == grp && bootstrap) {
            pmix_proc_t *xprocs = NULL;
            size_t nxprocs = 0;

            rc = pmix_server_grp_expand(procs, nprocs, &xprocs, &nxprocs);
            if (PMIX_SUCCESS == rc) {
                named = pmix_server_grp_is_participant(peer, xprocs, nxprocs);
                PMIX_PROC_FREE(xprocs, nxprocs);
            } else if (PMIX_ERR_NOT_FOUND != rc) {
                goto error;
            }
        }
        if (!named) {
            rc = PMIX_ERR_NOT_A_MEMBER;
            goto error;
        }
    }

    /* find/create the local tracker for this operation */
    rc = get_tracker(grpid, op, bootstrap, follower, addmembers, peer, procs, nprocs,
                     info, ninfo, &blk, &trk);
    if (PMIX_SUCCESS != rc) {
        /* it takes our arrays only on success, so everything we unpacked
         * is still ours to free at the error label */
        if (PMIX_ERR_NOMEM == rc) {
            PMIX_ERROR_LOG(rc);
        }
        goto error;
    }
    /* the tracker owns the info array now - the old PMIX_EXISTS arm here
     * freed it instead, which get_tracker has never returned and which
     * would have been a double free if it ever did */
    info = NULL;
    ninfo = 0;
    // grpid has been copied into the tracker
    free(grpid);
    grpid = NULL;
    // get_tracker copied the participant array into the tracker, so
    // release our unpacked copy - the tracker's trk->pcs is used from
    // here on
    if (NULL != procs) {
        PMIX_PROC_FREE(procs, nprocs);
        procs = NULL;
    }
    // mark as a construct op
    blk->grpop = op;
    // track the callback
    pmix_list_append(&trk->local_cbs, &cd->super);

    if (follower || bootstrap) {
        /* this is an add-member, so pass it up by itself. We cannot
         * know if there will be a group leader calling from this node,
         * so we cannot aggregate info from this proc. We therefore pass
         * everything up separately and rely on the host to properly
         * deal with it */
        /* freeze the local phase before the up-call, exactly as the main
         * path below does. The ordinary success arm of this branch returns
         * with the host holding the block and used to leave the flag
         * clear, so a later non-bootstrap call for the same group id -
         * get_tracker matches on the id alone - found the block, judged it
         * locally complete (a bootstrap block has def_complete set and
         * nlocal zero, so the predicate is trivially true) and handed the
         * same block to the host a second time. account_departed was
         * shielded from that only by its separate nlocal test. */
        blk->host_called = true;
        blk->host_trk = trk;
        grp_set_participants(blk, &trk->info, &trk->ninfo);
        rc = pmix_host_server.group(PMIX_GROUP_CONSTRUCT, blk->id, trk->pcs, trk->npcs,
                                    trk->info, trk->ninfo, grpcbfunc, blk);
        if (PMIX_SUCCESS == rc) {
            /* the host owes this block a completion - see the sweep in
             * _grpcbfunc, which must not free a block still owed one */
            blk->awaiting_host = true;
        }
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            // the host will not be calling back
            /* let the grpcbfunc threadshift the result */
            grpcbfunc(PMIX_SUCCESS, NULL, 0, blk, NULL, NULL);
            return PMIX_SUCCESS;
        }
        if (PMIX_SUCCESS != rc) {
            pmix_list_remove_item(&trk->local_cbs, &cd->super);
            // the trk will be released when we release the blk
            pmix_list_remove_item(&pmix_server_globals.grp_collectives, &blk->super);
            PMIX_RELEASE(blk);
            return rc;
        }
        return PMIX_SUCCESS;
    }

    /* count this call once, whatever the member's history - see
     * grp_member_joined */
    grp_member_joined(blk, trk, peer);

    /* arm the local-phase timeout if one was requested and not already set. It
     * bounds how long we wait for all local participants to contribute; once the
     * local phase completes and we forward to the host, the timer is deleted and
     * the host owns any further timeout (mirroring the fence family). */
    /* Not on a block the host already holds: a call can join one, and the
     * timer cancelled the host's operation and completed the block itself,
     * freeing it while the host still held it */
    if (0 < tmo && !blk->event_active && !blk->host_called) {
        PMIX_THREADSHIFT_DELAY(blk, group_timeout, tmo);
        blk->event_active = true;
    }

    /* are we locally complete? */
    if (blk->host_called || !grp_blk_locally_complete(blk)) {
        /* if we are not locally complete, then we are done */
        return PMIX_SUCCESS;
    }

    pmix_output_verbose(2, pmix_server_globals.group_output,
                        "local group op complete with %d procs",
                        (int) trk->npcs);

    rc = aggregate_info(blk);
    if (PMIX_SUCCESS != rc) {
        /* we only get here once every local participant has contributed, so
         * the block holds all of their caddies - releasing it would free
         * them without a reply and hang every one of them. Complete them
         * all with the error instead, and report success: grpcbfunc has
         * taken ownership of the caddies, this one included. */
        grpcbfunc(rc, NULL, 0, blk, NULL, NULL);
        return PMIX_SUCCESS;
    }
    /* if an expected member was lost before contributing, how we proceed
     * depends on the operation and its directives. For a construct without
     * PMIX_GROUP_FT_COLLECTIVE (the default), the group cannot form as
     * requested, so abort it rather than silently reduce the membership.
     * Otherwise the operation completes on the survivors. A destruct for which
     * PMIX_GROUP_NOTIFY_TERMINATION was requested completes cleanly (success),
     * with the survivors told which member was lost via a synthesized
     * PMIX_GROUP_MEMBER_FAILED event (see _grpcbfunc) - the event serving in
     * place of an error return. Every other survive path (a fault-tolerant
     * construct, or a destruct without notification) records the degraded status
     * in the block's info so the host sees it - matching the
     * fence/connect/disconnect families. The status slot is located by key (see
     * pmix_server_set_collective_status). */
    if (0 < pmix_list_get_size(&blk->departed)) {
        if (PMIX_GROUP_CONSTRUCT == op && !grp_ft_collective(blk)) {
            abort_construct(blk, PMIX_GROUP_CONSTRUCT_ABORT);
            return PMIX_SUCCESS;
        }
        if (!(PMIX_GROUP_DESTRUCT == op && grp_notify_termination(blk))) {
            pmix_server_set_collective_status(blk->info, blk->ninfo,
                                              PMIX_ERR_LOST_CONNECTION);
        }
    }
    /* local phase complete - delete the local-phase timer before handing the
     * block to the host, so a late internal timeout cannot race the host's
     * completion (which could return the block after we released it) */
    if (blk->event_active) {
        pmix_event_del(&blk->ev);
        blk->event_active = false;
    }
    // the local phase is complete - freeze it and pass up to the host
    blk->host_called = true;
    blk->host_trk = trk;
    grp_set_participants(blk, &blk->info, &blk->ninfo);
    rc = pmix_host_server.group(op, blk->id, trk->pcs, trk->npcs,
                                blk->info, blk->ninfo, grpcbfunc, blk);
    if (PMIX_SUCCESS == rc) {
        /* the host owes this block a completion - see the sweep in
         * _grpcbfunc, which must not free a block still owed one */
        blk->awaiting_host = true;
    }
    if (PMIX_SUCCESS != rc) {
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            /* let the grpcbfunc threadshift the result */
            grpcbfunc(PMIX_SUCCESS, NULL, 0, blk, NULL, NULL);
            return PMIX_SUCCESS;
        }
        /* the host refused after every local participant had contributed,
         * so the block holds all of their caddies. Detaching just this one
         * and releasing the block answers the caller and hangs everybody
         * else; hand the refusal to all of them through the same path the
         * PMIX_OPERATION_SUCCEEDED arm above uses. That also settles the
         * double-free this used to guard against: grpcbfunc owns the
         * caddies, so we must report success rather than let the
         * switchyard release this one a second time. */
        grpcbfunc(rc, NULL, 0, blk, NULL, NULL);
        return PMIX_SUCCESS;
    }

    return PMIX_SUCCESS;

error:
    /* nothing has been handed to a tracker yet on any path that lands
     * here, so everything we unpacked is still ours to free - the group id
     * and the participant array used to leak on every malformed request */
    if (NULL != grpid) {
        free(grpid);
    }
    if (NULL != procs) {
        PMIX_PROC_FREE(procs, nprocs);
    }
    if (NULL != info) {
        PMIX_INFO_FREE(info, ninfo);
    }
    return rc;
}

/* Account for a single departed participant in one in-flight group block, where
 * "departed" means the named rank will never contribute to this block - either
 * because its connection was lost (pmix_server_grp_peer_lost) or because it
 * voluntarily left the group (pmix_server_grp_member_left). Participation is
 * tracked by identity: if the rank has already contributed (a member tracker
 * holds a caddy with its name) its contribution stands and the departure is
 * ignored (Case A); otherwise the rank is recorded as departed so the block can
 * complete on the surviving participants instead of hanging (Case B), and if
 * that completes the local phase the block is forwarded to the host. The block
 * may be released (on error) - callers must iterate with FOREACH_SAFE. See
 * docs/how-things-work/collectives. */
/* The local phase of this block is complete and no further participant call
 * is coming, so finish it here: aggregate the contributions, apply the
 * departed-member policy, cancel the local-phase timer and hand the block
 * up. Every exit consumes the block - grpcbfunc replies to every caddy on
 * it and tears it down - so the caller must not touch it afterwards.
 *
 * Shared by the two paths that discover completeness without a participant
 * in hand: a departure that accounted for the last missing rank, and a
 * namespace registration that finally let the definition be computed. The
 * participant call in pmix_server_group has its own copy of this tail
 * because it also has to decide what to return to its caller. */
static void forward_to_host(grp_block_t *blk)
{
    grp_trk_t *trk;
    pmix_status_t rc;

    /* all non-bootstrap members carry the same membership, so use the
     * first - and mbrs is never empty, since get_tracker appends a
     * tracker to every block it creates */
    trk = (grp_trk_t *) pmix_list_get_first(&blk->mbrs);
    rc = aggregate_info(blk);
    if (PMIX_SUCCESS != rc) {
        /* every contributor's caddy is on this block - tell them */
        grpcbfunc(rc, NULL, 0, blk, NULL, NULL);
        return;
    }
    if (blk->expired) {
        /* ran out of time: the host decides, from its status and the
         * participants it has - which is why the departed policy below
         * does not apply */
        pmix_server_set_collective_status(blk->info, blk->ninfo, PMIX_ERR_TIMEOUT);
        goto handup;
    }
    /* if a member departed before contributing, the policy applies. For a
     * construct without PMIX_GROUP_FT_COLLECTIVE (the default), the group
     * cannot form as requested, so abort it rather than silently reduce the
     * membership. Otherwise complete on the survivors. A destruct for which
     * PMIX_GROUP_NOTIFY_TERMINATION was requested completes cleanly (the
     * survivors are told which member was lost via a synthesized
     * PMIX_GROUP_MEMBER_FAILED event in _grpcbfunc); every other survive
     * path records the degraded status in the block's info so the host sees
     * it, matching the fence/connect/disconnect families. */
    if (0 < pmix_list_get_size(&blk->departed)) {
        if (PMIX_GROUP_CONSTRUCT == blk->grpop && !grp_ft_collective(blk)) {
            abort_construct(blk, PMIX_GROUP_CONSTRUCT_ABORT);
            return;
        }
        if (!(PMIX_GROUP_DESTRUCT == blk->grpop && grp_notify_termination(blk))) {
            pmix_server_set_collective_status(blk->info, blk->ninfo,
                                              PMIX_ERR_LOST_CONNECTION);
        }
    }
handup:
    /* delete the local-phase timer before handing the block to the host,
     * so a late internal timeout cannot race the host's completion */
    if (blk->event_active) {
        pmix_event_del(&blk->ev);
        blk->event_active = false;
    }
    blk->host_called = true;
    blk->host_trk = trk;
    grp_set_participants(blk, &blk->info, &blk->ninfo);
    rc = pmix_host_server.group(blk->grpop, blk->id, trk->pcs, trk->npcs,
                                blk->info, blk->ninfo, grpcbfunc, blk);
    if (PMIX_SUCCESS == rc) {
        /* the host owes this block a completion - see the sweep in
         * _grpcbfunc, which must not free a block still owed one */
        blk->awaiting_host = true;
    }
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        /* the host will not call back - drive completion ourselves */
        grpcbfunc(PMIX_SUCCESS, NULL, 0, blk, NULL, NULL);
    } else if (PMIX_SUCCESS != rc) {
        /* nothing else will answer these participants */
        grpcbfunc(rc, NULL, 0, blk, NULL, NULL);
    }
}

static void account_departed(grp_block_t *blk, const pmix_proc_t *proc)
{
    grp_trk_t *trk;
    pmix_server_caddy_t *scd;
    pmix_proclist_t *dp;
    bool ismbr, contributed, known;
    size_t n;

    /* bootstrap/follower blocks are passed up per-call and never wait on a
     * local count (nlocal == 0), so nothing here can hang; and a block that
     * has already been forwarded to the host has a frozen local phase.
     * Skip both. */
    if (0 == blk->nlocal || blk->host_called) {
        return;
    }
    /* is this proc an expected member of this group, and has its rank
     * already contributed? */
    ismbr = false;
    contributed = false;
    PMIX_LIST_FOREACH (trk, &blk->mbrs, grp_trk_t) {
        for (n = 0; n < trk->npcs; n++) {
            if (PMIX_CHECK_NAMES(&trk->pcs[n], proc)) {
                ismbr = true;
                break;
            }
        }
        PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
            if (PMIX_CHECK_NAMES(&scd->peer->info->pname, proc)) {
                contributed = true;
                break;
            }
        }
        if (contributed) {
            break;
        }
    }
    if (!ismbr || contributed) {
        /* not a participant, or Case A (already contributed - its
         * contribution and data stand, so ignore the departure) */
        return;
    }
    /* a member lost before the block was counted, back since, and lost
     * again before calling: nlocal never counted it, so neither may its
     * departure */
    PMIX_LIST_FOREACH (dp, &blk->excluded, pmix_proclist_t) {
        if (PMIX_CHECK_NAMES(&dp->proc, proc)) {
            return;
        }
    }
    /* Case B: the rank had not yet contributed and never will. Record it as
     * departed (once) so the block can complete on the survivors. */
    known = false;
    PMIX_LIST_FOREACH (dp, &blk->departed, pmix_proclist_t) {
        if (PMIX_CHECK_NAMES(&dp->proc, proc)) {
            known = true;
            break;
        }
    }
    if (!known) {
        dp = PMIX_NEW(pmix_proclist_t);
        if (NULL == dp) {
            /* we cannot record the departure, so we must not go on to ask
             * whether it completed the local phase - the count would be
             * short and the block would sit there waiting on a rank that
             * is never coming */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
        PMIX_LOAD_PROCID(&dp->proc, proc->nspace, proc->rank);
        pmix_list_append(&blk->departed, &dp->super);
    }
    /* did that complete the local phase? if so we must forward to the host
     * now - no further participant call will arrive to do it for us. All
     * non-bootstrap members carry the same membership, so use the first. */
    if (grp_blk_locally_complete(blk)) {
        forward_to_host(blk);
    }
}

/* Re-examine every in-flight group block now that a namespace registration,
 * or a namespace's end, has changed what this server knows about its
 * participants.
 *
 * check_definition_complete() gives up as soon as it meets a participant
 * namespace this server has not been told about, and until this existed the
 * ONLY thing that ever called it again was the arrival of another local
 * participant. So a group naming a namespace that registers late - or that
 * places no procs here at all, and is therefore registered only after the
 * job it belongs to is set up - was never marked definition-complete once
 * its last local participant had already contributed. The block sat on
 * grp_collectives for the life of the server with every one of those
 * participants blocked in PMIx_Group_construct.
 *
 * This is the group family's counterpart to the collective-tracker walk
 * that _register_nspace and _register_client already do for the fence
 * family, and it is called from the same two places - and when a job ends,
 * which settles what a block was waiting to be told of it. Iterate SAFE: a
 * block that completes here is answered and freed before we return to it. */
void pmix_server_grp_check_pending(void)
{
    grp_block_t *blk, *bnext;

    PMIX_LIST_FOREACH_SAFE (blk, bnext, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (blk->host_called) {
            /* the local phase is frozen - nothing here can change it */
            continue;
        }
        check_definition_complete(blk);
        if (grp_blk_locally_complete(blk)) {
            forward_to_host(blk);
        }
    }
}

/* Account for a lost peer across all in-flight group construct/destruct blocks.
 * This is the group-family analog of pmix_server_trk_peer_lost(), expressed in
 * the group's two-level structure, and is called from the same handler. See
 * account_departed().
 *
 * As there, "lost" means an abnormal termination: a peer that dropped its
 * connection by calling PMIx_Finalize remains an expected participant (its
 * rank stays registered and counted, so it may PMIx_Init again and
 * contribute), and recording it as departed would let a block complete
 * without it. See pmix_server_trk_peer_lost() and issue #4113. */
void pmix_server_grp_peer_lost(pmix_peer_t *peer)
{
    pmix_proc_t proc;

    if (peer->finalized) {
        /* an orderly departure - not a loss */
        return;
    }

    /* the peer's identity is carried as a pmix_name_t; account_departed works
     * in terms of pmix_proc_t (as the group membership arrays do), so convert */
    PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);
    pmix_server_grp_proc_lost(&proc);
}

/* The same for a process known only by name - see pmix_server_trk_proc_lost()
 * for when that is all there is. The caller has decided this is a loss. */
void pmix_server_grp_proc_lost(const pmix_proc_t *proc)
{
    grp_block_t *blk, *bnext;

    PMIX_LIST_FOREACH_SAFE (blk, bnext, &pmix_server_globals.grp_collectives, grp_block_t) {
        account_departed(blk, proc);
    }
}

/* A connection has closed, however it came to. Release each block still
 * collecting that it called on if no other caller of that block is still
 * connected: there is nobody to answer, and the members that have not
 * called may never do so. The host has not been told of such a block. A
 * member that does call later starts the operation again.
 *
 * While another caller is connected, the block and the closed connection's
 * call both stand (Case A). Call this once peer->closed is set, and after
 * any loss has been accounted for, which may send a block to the host. */
void pmix_server_grp_peer_closed(const pmix_peer_t *peer)
{
    grp_block_t *blk, *bnext;
    grp_trk_t *trk;
    pmix_server_caddy_t *scd;
    bool called, live;

    PMIX_LIST_FOREACH_SAFE (blk, bnext, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (blk->host_called) {
            continue;
        }
        called = false;
        live = false;
        PMIX_LIST_FOREACH (trk, &blk->mbrs, grp_trk_t) {
            PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
                if (scd->peer == peer) {
                    called = true;
                } else if (!scd->peer->closed) {
                    live = true;
                }
            }
        }
        if (called && !live) {
            pmix_output_verbose(2, pmix_server_globals.group_output,
                                "group %s: every local caller has gone", blk->id);
            pmix_list_remove_item(&pmix_server_globals.grp_collectives, &blk->super);
            /* this stops its timer */
            PMIX_RELEASE(blk);
        }
    }
}

/* The group half of pmix_server_trk_rank_added: a block whose count was
 * settled before the growth that added this rank does not wait for it, and
 * counts it in if it calls (grp_member_joined). A block not yet settled
 * counts it when it is. */
/* whether one of a block's calls is the rank's */
static bool grp_has_contribution(grp_block_t *blk, const pmix_proc_t *proc)
{
    grp_trk_t *t;
    pmix_server_caddy_t *scd;

    PMIX_LIST_FOREACH (t, &blk->mbrs, grp_trk_t) {
        PMIX_LIST_FOREACH (scd, &t->local_cbs, pmix_server_caddy_t) {
            if (NULL != scd->peer && NULL != scd->peer->info &&
                NULL != scd->peer->info->pname.nspace &&
                proc->rank == scd->peer->info->pname.rank &&
                0 == strncmp(proc->nspace, scd->peer->info->pname.nspace, PMIX_MAX_NSLEN)) {
                return true;
            }
        }
    }
    return false;
}

void pmix_server_grp_rank_added(const pmix_proc_t *proc, uint32_t epoch)
{
    grp_block_t *blk;
    grp_trk_t *trk;
    size_t n;

    PMIX_LIST_FOREACH (blk, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (!blk->def_complete || blk->host_called || epoch <= blk->grow_epoch ||
            pmix_server_proclist_has(&blk->departed, proc->nspace, proc->rank) ||
            grp_has_contribution(blk, proc)) {
            /* a block holding the rank as departed, or holding its call,
             * counts it from there - see pmix_server_trk_rank_added */
            continue;
        }
        trk = (grp_trk_t *) pmix_list_get_first(&blk->mbrs);
        for (n = 0; n < trk->npcs; n++) {
            if (0 == strncmp(trk->pcs[n].nspace, proc->nspace, PMIX_MAX_NSLEN) &&
                (PMIX_RANK_WILDCARD == trk->pcs[n].rank ||
                 proc->rank == trk->pcs[n].rank)) {
                pmix_server_proclist_add(&blk->excluded, proc->nspace, proc->rank);
                break;
            }
        }
    }
}

/* The group half of pmix_server_trk_room_dropped: a block whose count was
 * settled at or after the growth that made the dropped room, over a
 * membership naming the whole namespace, stops waiting for those procs -
 * and goes up if that leaves it complete */
void pmix_server_grp_room_dropped(const char *nspace, uint32_t epoch, size_t n)
{
    grp_block_t *blk, *bnext;
    grp_trk_t *trk;
    bool wildcard;
    size_t i;

    PMIX_LIST_FOREACH_SAFE (blk, bnext, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (!blk->def_complete || blk->host_called || epoch > blk->grow_epoch ||
            0 == blk->nlocal) {
            continue;
        }
        trk = (grp_trk_t *) pmix_list_get_first(&blk->mbrs);
        if (trk == (grp_trk_t *) pmix_list_get_end(&blk->mbrs)) {
            continue;
        }
        wildcard = false;
        for (i = 0; i < trk->npcs; i++) {
            if (PMIX_RANK_WILDCARD == trk->pcs[i].rank &&
                0 == strncmp(trk->pcs[i].nspace, nspace, PMIX_MAX_NSLEN)) {
                wildcard = true;
                break;
            }
        }
        if (!wildcard) {
            continue;
        }
        blk->nlocal -= (n < blk->nlocal) ? (uint32_t) n : blk->nlocal;
        if (grp_blk_locally_complete(blk)) {
            forward_to_host(blk);
        }
    }
}

/* Account for a member voluntarily leaving a group (via PMIx_Group_leave, which
 * generates a PMIX_GROUP_LEFT event that the server intercepts). A voluntary
 * leave is the deliberate cousin of a lost participant: any in-flight
 * construct/destruct block for that group that was still waiting on the departed
 * member must complete on the survivors rather than hang. Unlike a lost
 * connection, this is scoped to the one named group. See account_departed(). */
void pmix_server_grp_member_left(const char *grpid, const pmix_proc_t *proc)
{
    grp_block_t *blk, *bnext;

    PMIX_LIST_FOREACH_SAFE (blk, bnext, &pmix_server_globals.grp_collectives, grp_block_t) {
        if (0 != strcmp(grpid, blk->id)) {
            continue;
        }
        account_departed(blk, proc);
    }
}
