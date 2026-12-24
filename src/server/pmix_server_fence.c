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

#include "src/class/pmix_hotel.h"
#include "src/class/pmix_list.h"
#include "src/common/pmix_attributes.h"
#include "src/common/pmix_iof.h"
#include "src/hwloc/pmix_hwloc.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/pcompress/pcompress.h"
#include "src/mca/plog/plog.h"
#include "src/mca/pnet/pnet.h"
#include "src/mca/psensor/psensor.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"
#include "src/util/pmix_fnv.h"

#include "src/client/pmix_client_ops.h"
#include "pmix_server_ops.h"

/* The rank_blob_t type to collect processes blobs,
 * this list afterward will form a node modex blob. */
typedef struct {
    pmix_list_item_t super;
    pmix_buffer_t *buf;
} rank_blob_t;

static void bufcon(rank_blob_t *p)
{
    p->buf = NULL;
}
static void bufdes(rank_blob_t *p)
{
    if (NULL != p->buf) {
        PMIX_RELEASE(p->buf);
    }
}
static PMIX_CLASS_INSTANCE(rank_blob_t,
                           pmix_list_item_t,
                           bufcon, bufdes);

static pmix_status_t modex_log_append(pmix_rank_info_t *info, pmix_kval_t *kv, bool deleted);
static pmix_modex_mark_t *modex_mark_get(pmix_rank_info_t *info, uint64_t sig);
static pmix_modex_mark_t *modex_mark_find(pmix_rank_info_t *info, uint64_t sig);
static void modex_log_reclaim(pmix_rank_info_t *info);

static pmix_status_t commit(pmix_peer_t *peer, pmix_buffer_t *buf);

/* The deletions a commit makes - the client's own, and the published
 * values a re-put withdraws - are sent as one notice to each peer, after
 * the commit has done what it can: a deletion made before a later part of
 * the commit failed has still been made */
pmix_status_t pmix_server_commit(pmix_peer_t *peer, pmix_buffer_t *buf)
{
    pmix_status_t rc;

    pmix_server_deleted_begin();
    rc = commit(peer, buf);
    pmix_server_deleted_end();
    return rc;
}

static pmix_status_t commit(pmix_peer_t *peer, pmix_buffer_t *buf)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_buffer_t b2;
    pmix_kval_t *kp;
    pmix_scope_t scope;
    pmix_namespace_t *nptr;
    pmix_rank_info_t *info;
    pmix_proc_t proc;
    pmix_dmdx_remote_t *dcd, *dcdnext;
    char *data;
    size_t sz;

    /* shorthand */
    info = peer->info;
    nptr = peer->nptr;
    pmix_strncpy(proc.nspace, nptr->nspace, PMIX_MAX_NSLEN);
    proc.rank = info->pname.rank;

    pmix_output_verbose(2, pmix_server_globals.fence_output,
                        "%s:%d EXECUTE COMMIT FOR %s:%d",
                        pmix_globals.myid.nspace, pmix_globals.myid.rank, nptr->nspace,
                        info->pname.rank);

    /* this buffer will contain one or more buffers, each
     * representing a different scope. These need to be locally
     * stored separately so we can provide required data based
     * on the requestor's location */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &scope, &cnt, PMIX_SCOPE);
    while (PMIX_SUCCESS == rc) {
        /* Screen the scope before consuming the block it labels. There
         * used to be no else arm below, so a scope this server did not
         * recognize silently dropped every kval in its block and carried
         * on - the wrong answer for a peer telling us something we cannot
         * act on. PMIX_INTERNAL is rejected too: it names data that never
         * leaves the process, so it has no business on the wire. */
        if (PMIX_LOCAL != scope && PMIX_REMOTE != scope && PMIX_GLOBAL != scope
            && PMIX_DEL_LOCAL != scope && PMIX_DEL_REMOTE != scope
            && PMIX_DEL_GLOBAL != scope) {
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            return PMIX_ERR_BAD_PARAM;
        }
        /* unpack and store the blob */
        cnt = 1;
        PMIX_CONSTRUCT(&b2, pmix_buffer_t);
        PMIX_BFROPS_ASSIGN_TYPE(peer, &b2);
        PMIX_BFROPS_UNPACK(rc, peer, buf, &b2, &cnt, PMIX_BUFFER);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&b2);
            return rc;
        }
        /* unpack the buffer and store the values - we store them
         * in this peer's native GDS component so that other local
         * procs from that nspace can access it */
        kp = PMIX_NEW(pmix_kval_t);
        if (NULL == kp) {
            /* the unpack below writes straight through this pointer */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            PMIX_DESTRUCT(&b2);
            return PMIX_ERR_NOMEM;
        }
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, peer, &b2, kp, &cnt, PMIX_KVAL);
        while (PMIX_SUCCESS == rc) {
            /* Only a key PMIx_Put takes may be committed - the "pmix"
             * prefix belongs to the Standard and the library, except for
             * the PMIX_QUALIFIED_VALUE carrier, whose first element names
             * the key the value is stored under and is held to the same
             * rule (pmix_value_may_be_put). A reserved key is dropped
             * here, before it reaches the store or the modex log, and the
             * rest of the commit goes ahead: the client's own keys are no
             * less valid for having arrived beside it. This client library
             * drops such a key at PMIx_Put, so it reaches us only from a
             * peer that does not. */
            if (NULL != kp->key && !pmix_value_may_be_put(kp->key, kp->value)) {
                pmix_output_verbose(1, pmix_server_globals.fence_output,
                                    "%s commit from %s: dropping reserved key %s",
                                    PMIX_NAME_PRINT(&pmix_globals.myid),
                                    PMIX_PEER_PRINT(peer), kp->key);
                goto next;
            }
            /* A module whose copy of a published value is the only one -
             * gds/shmem3's local chain - puts what it holds of this key
             * back into our store first, so the change below is applied
             * to everything the key had (see PMIX_GDS_LOCAL_COMMITTING). A
             * failure there would apply the change to part of it, so it
             * fails the commit as a failed store does. */
            PMIX_GDS_LOCAL_COMMITTING(rc, nptr, peer, &proc, scope, kp);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kp);
                PMIX_DESTRUCT(&b2);
                return rc;
            }
            if (PMIX_LOCAL == scope || PMIX_GLOBAL == scope) {
                PMIX_GDS_STORE_KV(rc, peer, &proc, scope, kp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_RELEASE(kp);
                    PMIX_DESTRUCT(&b2);
                    return rc;
                }
                /* A module that shares this node's data outside our own
                 * store - gds/shmem3's local chain - is told what its
                 * next generation owes. Its failing costs only speed:
                 * the value is in our store, which answers for it. */
                {
                    pmix_status_t lrc;
                    PMIX_GDS_LOCAL_COMMITTED(lrc, nptr, peer, &proc, kp);
                    if (PMIX_SUCCESS != lrc) {
                        PMIX_ERROR_LOG(lrc);
                    }
                }
            }
            if (PMIX_REMOTE == scope || PMIX_GLOBAL == scope) {
                PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, kp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_RELEASE(kp);
                    PMIX_DESTRUCT(&b2);
                    return rc;
                }
            }
            /* A delete goes to the same store its counterpart would
             * have, and the module removes the key rather than adding
             * it. */
            if (PMIX_DEL_LOCAL == scope || PMIX_DEL_GLOBAL == scope) {
                PMIX_GDS_STORE_KV(rc, peer, &proc, scope, kp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_RELEASE(kp);
                    PMIX_DESTRUCT(&b2);
                    return rc;
                }
            }
            if (PMIX_DEL_REMOTE == scope || PMIX_DEL_GLOBAL == scope) {
                PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, kp);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_RELEASE(kp);
                    PMIX_DESTRUCT(&b2);
                    return rc;
                }
            }
            if (PMIX_DEL_LOCAL == scope || PMIX_DEL_REMOTE == scope
                || PMIX_DEL_GLOBAL == scope) {
                /* The stores above went to "hash" - shmem3 leaves its
                 * store slot NULL and the macro falls back. A namespace
                 * served by shmem3 keeps its copy in a shared segment it
                 * cannot rewrite, so tell that module separately. */
                PMIX_GDS_DEL_KEY(rc, nptr, &proc, kp->key);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                }
                /* our store is corrected; the local clients that cached
                 * this key still have it. The requester applied it to
                 * its own store before sending, so skip it. */
                pmix_server_notify_deleted(&proc, scope, kp->key, peer);
            }
            if (PMIX_DEL_REMOTE == scope || PMIX_DEL_GLOBAL == scope) {
                /* Servers on other nodes have to be told too, and
                 * removing the key here cannot tell them: the modex is
                 * additive, so a contribution that simply no longer
                 * carries the key removes nothing at the far end. The
                 * deletion is therefore said out loud, as a tombstone on
                 * the log, which a contribution sends as the key with a
                 * PMIX_UNDEF value.
                 *
                 * The tombstone replaces the key's entry on the log
                 * rather than simply removing it, because a participant
                 * set that already holds the key must be told. One whose
                 * mark is still behind the value is sent the tombstone
                 * for a key it never had, which its datastore ignores -
                 * so a single entry answers every set, and the mark
                 * decides who is sent it. Removing the entry without a
                 * tombstone would be the wrong answer for all of them:
                 * the sets that hold it would never hear.
                 *
                 * A failure here fails the commit rather than drop the
                 * tombstone. A deletion that is not recorded is never
                 * announced, and nothing will re-announce it - the key
                 * is gone from our own store, so no later contribution
                 * mentions it, and every server on another node goes on
                 * serving the value forever. */
                rc = modex_log_append(info, kp, true);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_RELEASE(kp);
                    PMIX_DESTRUCT(&b2);
                    return rc;
                }
            }
            if (PMIX_REMOTE == scope || PMIX_GLOBAL == scope) {
                /* Record it for every fence still to come. Appending
                 * here rather than at the top of the loop is deliberate:
                 * the two error returns above leave the loop with the
                 * kval only partly stored, and those must not reach the
                 * log. */
                rc = modex_log_append(info, kp, false);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    PMIX_RELEASE(kp);
                    PMIX_DESTRUCT(&b2);
                    return rc;
                }
            }
        next:
            PMIX_RELEASE(kp); // maintain accounting
            kp = PMIX_NEW(pmix_kval_t);
            if (NULL == kp) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_DESTRUCT(&b2);
                return PMIX_ERR_NOMEM;
            }
            cnt = 1;
            PMIX_BFROPS_UNPACK(rc, peer, &b2, kp, &cnt, PMIX_KVAL);
        }
        PMIX_RELEASE(kp); // maintain accounting
        PMIX_DESTRUCT(&b2);
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, peer, buf, &scope, &cnt, PMIX_SCOPE);
    }
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    rc = PMIX_SUCCESS;
    /* mark us as having successfully received a blob from this proc */
    info->modex_recvd = true;

    /* update the commit counter */
    peer->commit_cnt++;

    /* see if anyone remote is waiting on this data - could be more than one */
    PMIX_LIST_FOREACH_SAFE (dcd, dcdnext, &pmix_server_globals.remote_pnd, pmix_dmdx_remote_t) {
        if (0 != strncmp(dcd->cd->proc.nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
            continue;
        }
        if (dcd->cd->proc.rank == info->pname.rank) {
            bool wait;

            /* a request parked before we knew this job is checked now -
             * see docs/hosts/access-control.rst */
            rc = pmix_server_access_check_remote(nptr, dcd->cd->info, dcd->cd->ninfo);
            if (PMIX_SUCCESS != rc) {
                pmix_list_remove_item(&pmix_server_globals.remote_pnd, &dcd->super);
                dcd->cd->cbfunc(rc, NULL, 0, dcd->cd->cbdata);
                PMIX_RELEASE(dcd);
                continue;
            }
            /* we may be able to fulfill this request now - unless the key
             * it needs is still not here, in which case it stays parked
             * for the next commit (see pmix_server_dmodex_answer) */
            rc = pmix_server_dmodex_answer(&proc, dcd->cd->info, dcd->cd->ninfo,
                                           &data, &sz, &wait);
            if (wait) {
                continue;
            }
            pmix_list_remove_item(&pmix_server_globals.remote_pnd, &dcd->super);
            /* execute the callback */
            dcd->cd->cbfunc(rc, data, sz, dcd->cd->cbdata);
            if (NULL != data) {
                free(data);
            }
            /* we have finished this request */
            PMIX_RELEASE(dcd);
        }
    }
    /* see if anyone local is waiting on this data- could be more than one */
    rc = pmix_pending_resolve(nptr, info->pname.rank, PMIX_SUCCESS, NULL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    return rc;
}

/* Whether two lists of "n" name the same procs. A caller may give the list
 * in an order of its own, and may name a proc more than once. */
static bool same_participants(const pmix_proc_t *a, const pmix_proc_t *b, size_t n)
{
    pmix_proc_set_t in_a, in_b;
    bool same = false;
    size_t i;

    for (i = 0; i < n; i++) {
        if (a[i].rank != b[i].rank || 0 != strncmp(a[i].nspace, b[i].nspace, PMIX_MAX_NSLEN)) {
            break;
        }
    }
    if (i == n) {
        return true;
    }
    if (1 == n) {
        return false;
    }
    if (PMIX_SUCCESS != pmix_proc_set_init(&in_a, n, false)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return false;
    }
    if (PMIX_SUCCESS != pmix_proc_set_init(&in_b, n, false)) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        pmix_proc_set_fini(&in_a);
        return false;
    }
    for (i = 0; i < n; i++) {
        /* neither set grows past the size it was made for */
        (void) pmix_proc_set_add(&in_a, a[i].nspace, a[i].rank, i);
    }
    for (i = 0; i < n; i++) {
        if (!pmix_proc_set_has(&in_a, b[i].nspace, b[i].rank, NULL)) {
            break;
        }
        (void) pmix_proc_set_add(&in_b, b[i].nspace, b[i].rank, i);
    }
    same = (i == n && in_a.nprocs == in_b.nprocs);
    pmix_proc_set_fini(&in_a);
    pmix_proc_set_fini(&in_b);
    return same;
}

/* get an existing object for tracking LOCAL participation in a collective
 * operation such as "fence". The only way this function can be
 * called is if at least one local client process is participating
 * in the operation. Thus, we know that at least one process is
 * involved AND has called the collective operation.
 *
 * NOTE: the host server *cannot* call us with a collective operation
 * as there is no mechanism by which it can do so. We call the host
 * server only after all participating local procs have called us.
 * So it is impossible for us to be called with a collective without
 * us already knowing about all local participants.
 *
 * procs - the array of procs participating in the collective,
 *         regardless of location
 * nprocs - the number of procs in the array
 */
pmix_server_trkr_t *pmix_server_get_tracker(char *id, pmix_proc_t *procs,
                                            size_t nprocs, pmix_cmd_t type)
{
    pmix_server_trkr_t *trk;
    size_t i, j, sz;
    pmix_proclist_t *p;
    pmix_proc_t *ptr;
    pmix_list_t cache;
    pmix_proc_set_t set;

    pmix_output_verbose(5, pmix_server_globals.fence_output,
                        "pmix_server_get_tracker called with %d procs",
                        (int) nprocs);

    /* bozo check - should never happen outside of programmer error */
    if (NULL == procs && NULL == id) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return NULL;
    }

    /* there is no shortcut way to search the trackers - all
     * we can do is perform a brute-force search. Fortunately,
     * it is highly unlikely that there will be more than one
     * or two active at a time, and they are most likely to
     * involve only a single proc with WILDCARD rank - so this
     * shouldn't take long */
    PMIX_LIST_FOREACH (trk, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        /* a tracker whose completion has been driven is on its way out -
         * its handler is thread-shifted and will reply to everyone on
         * local_cbs, unlink the tracker and release it. It is still on
         * this list until then, but it must not take a new participant:
         * that caddy would be freed with the tracker without ever being
         * answered, hanging a client whose only mistake was to call the
         * next collective quickly. Skip it and let the caller open a
         * fresh tracker for the new operation. */
        if (trk->completion_fired) {
            continue;
        }
        /* Collective operation if unique identified by
         * the set of participating processes and the type of collective,
         * or by the operation ID
         */
        if (NULL != id) {
            if (NULL != trk->id && 0 == strcmp(id, trk->id)) {
                PMIX_CONSTRUCT(&cache, pmix_list_t);
                /* update tracked procs to include the given ones,
                 * filtered to only keep unique entries */
                if (NULL != procs) {
                    if (PMIX_SUCCESS != pmix_proc_set_init(&set, trk->npcs, true)) {
                        /* hand back the tracker without the new
                         * participants, as the allocation failures below
                         * do - returning NULL would have the caller create
                         * a second tracker for an id that already has one */
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                        PMIX_LIST_DESTRUCT(&cache);
                        return trk;
                    }
                    /* the set does not grow past the size it was made for */
                    for (j = 0; j < trk->npcs; j++) {
                        (void) pmix_proc_set_add(&set, trk->pcs[j].nspace, trk->pcs[j].rank, j);
                    }
                    for (j = 0; j < nprocs; j++) {
                        if (pmix_proc_set_match(&set, procs[j].nspace, procs[j].rank, NULL)) {
                            // match - can ignore it
                            continue;
                        }
                        // new proc, so we need to add it
                        p = PMIX_NEW(pmix_proclist_t);
                        if (NULL == p) {
                            break;
                        }
                        memcpy(&p->proc, &procs[j], sizeof(pmix_proc_t));
                        pmix_list_append(&cache, &p->super);
                    }
                    pmix_proc_set_fini(&set);
                    if (j < nprocs) {
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                        PMIX_LIST_DESTRUCT(&cache);
                        return trk;
                    }
                }
                i = pmix_list_get_size(&cache);
                if (0 < i) {
                    sz = trk->npcs + i;
                    PMIX_PROC_CREATE(ptr, sz);
                    if (NULL == ptr) {
                        /* nothing screens this allocation downstream - the
                         * next statement copies into it. Hand back the
                         * tracker we found without the new participants
                         * rather than dereferencing NULL; returning NULL
                         * would be worse still, as the caller would then
                         * create a second tracker for an id that already
                         * has one */
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                        PMIX_LIST_DESTRUCT(&cache);
                        return trk;
                    }
                    memcpy(ptr, trk->pcs, trk->npcs * sizeof(pmix_proc_t));
                    j = trk->npcs;
                    PMIX_LIST_FOREACH(p, &cache, pmix_proclist_t) {
                        memcpy(&ptr[j], &p->proc, sizeof(pmix_proc_t));
                        ++j;
                    }
                    PMIX_PROC_FREE(trk->pcs, trk->npcs);
                    trk->pcs = ptr;
                    trk->npcs = sz;
                }
                PMIX_LIST_DESTRUCT(&cache);
                return trk;
            }
        } else {
            // id must have been NULL, so we know procs is not
            if (nprocs != trk->npcs) {
                continue;
            }
            if (type != trk->type) {
                continue;
            }
            if (same_participants(procs, trk->pcs, nprocs)) {
                return trk;
            }
        }
    }
    /* No tracker was found */
    return NULL;
}

/* create a new object for tracking LOCAL participation in a collective
 * operation such as "fence". The only way this function can be
 * called is if at least one local client process is participating
 * in the operation. Thus, we know that at least one process is
 * involved AND has called the collective operation.
 *
 * NOTE: the host server *cannot* call us with a collective operation
 * as there is no mechanism by which it can do so. We call the host
 * server only after all participating local procs have called us.
 * So it is impossible for us to be called with a collective without
 * us already knowing about all local participants.
 *
 * procs - the array of procs participating in the collective,
 *         regardless of location
 * nprocs - the number of procs in the array
 */
pmix_server_trkr_t *pmix_server_new_tracker(char *id, pmix_proc_t *procs,
                                            size_t nprocs, pmix_cmd_t type)
{
    pmix_server_trkr_t *trk;
    size_t i;
    bool all_def;
    pmix_namespace_t *nptr, *ns;
    pmix_nspace_t first;

    pmix_output_verbose(5, pmix_server_globals.fence_output,
                        "pmix_server_new_tracker called with %d procs",
                        (int) nprocs);

    /* bozo check - should never happen outside of programmer error */
    if (NULL == procs && NULL == id) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return NULL;
    }

    pmix_output_verbose(5, pmix_server_globals.fence_output,
                        "adding new tracker %s with %d procs",
                        (NULL == id) ? "NO-ID" : id, (int) nprocs);

    /* this tracker is new - create it */
    trk = PMIX_NEW(pmix_server_trkr_t);
    if (NULL == trk) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }
    trk->type = type;

    if (NULL != id) {
        trk->id = strdup(id);
        if (NULL == trk->id) {
            /* an id-keyed tracker that cannot remember its id would be
             * invisible to pmix_server_get_tracker, so every later
             * contribution to this collective would open a tracker of
             * its own and none of them would ever complete */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            PMIX_RELEASE(trk);
            return NULL;
        }
    }

    if (NULL == procs) {
        // we are done
        trk->def_complete = true;
        pmix_list_append(&pmix_server_globals.collectives, &trk->super);
        return trk;
    }

    /* copy the procs */
    PMIX_PROC_CREATE(trk->pcs, nprocs);
    if (NULL == trk->pcs) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_RELEASE(trk);
        return NULL;
    }
    memcpy(trk->pcs, procs, nprocs * sizeof(pmix_proc_t));
    trk->npcs = nprocs;
    trk->local = true;
    trk->nlocal = 0;

    all_def = true;
    PMIX_LOAD_NSPACE(first, NULL);
    for (i = 0; i < nprocs; i++) {
        /* what follows is about the nspace, not the proc */
        if (0 < i && 0 == strncmp(procs[i].nspace, procs[i - 1].nspace, PMIX_MAX_NSLEN)) {
            continue;
        }
        /* is this nspace known to us? */
        nptr = NULL;
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(procs[i].nspace, ns->nspace)) {
                nptr = ns;
                break;
            }
        }
        /* check if multiple nspaces are involved in this operation */
        if (0 == strlen(first)) {
            PMIX_LOAD_NSPACE(first, procs[i].nspace);
        } else if (!PMIX_CHECK_NSPACE(first, procs[i].nspace)) {
            trk->hybrid = true;
        }
        if (NULL == nptr) {
            /* We do not know about this nspace. If a local process of it
             * is going to participate, the host is required to have
             * registered either the nspace or one of its clients before
             * that process calls in - so either this nspace has no local
             * procs, or we have not been told about it yet and cannot
             * tell which. Assume the former, as this code always has:
             * the alternative is to wait for a namespace that may never
             * arrive. The assumption is repaired rather than avoided -
             * pmix_server_trk_count_nspace is called again when the
             * namespace registers and when one of its procs contributes,
             * either of which proves the assumption wrong in time to
             * correct nlocal. */
            trk->local = false;
            continue;
        }
        if (0 == nptr->nlocalprocs) {
            /* the host has informed us that this nspace has no local procs */
            pmix_output_verbose(5, pmix_server_globals.fence_output,
                                "pmix_server_new_tracker: nspace %s has no local procs",
                                procs[i].nspace);
            trk->local = false;
            continue;
        }
        /* Count it - once, and only if it can be counted in full. The
         * tracker's nspace list is the ledger every caller consults, so
         * a namespace that cannot be settled yet is left off it and the
         * tracker is marked definition-incomplete instead. */
        if (!pmix_server_trk_count_nspace(trk, nptr)) {
            all_def = false;
        }
    }

    if (all_def) {
        trk->def_complete = true;
    }
    pmix_list_append(&pmix_server_globals.collectives, &trk->super);
    return trk;
}

/* Is this rank on a list of pmix_proclist_t? Compared exactly - a
 * wildcard rank on either side names one rank here, not every rank. */
static pmix_proclist_t *proclist_find(pmix_list_t *list, const char *nspace, pmix_rank_t rank)
{
    pmix_proclist_t *p;

    PMIX_LIST_FOREACH (p, list, pmix_proclist_t) {
        if (p->proc.rank == rank && 0 == strncmp(p->proc.nspace, nspace, PMIX_MAX_NSLEN)) {
            return p;
        }
    }
    return NULL;
}

bool pmix_server_proclist_has(pmix_list_t *list, const char *nspace, pmix_rank_t rank)
{
    return (NULL != proclist_find(list, nspace, rank));
}

bool pmix_server_proclist_add(pmix_list_t *list, const char *nspace, pmix_rank_t rank)
{
    pmix_proclist_t *p;

    if (NULL != proclist_find(list, nspace, rank)) {
        return true;
    }
    p = PMIX_NEW(pmix_proclist_t);
    if (NULL == p) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return false;
    }
    PMIX_LOAD_PROCID(&p->proc, nspace, rank);
    pmix_list_append(list, &p->super);
    return true;
}

bool pmix_server_proclist_remove(pmix_list_t *list, const char *nspace, pmix_rank_t rank)
{
    pmix_proclist_t *p = proclist_find(list, nspace, rank);

    if (NULL == p) {
        return false;
    }
    pmix_list_remove_item(list, &p->super);
    PMIX_RELEASE(p);
    return true;
}

static int compare_ranks(const void *a, const void *b)
{
    const pmix_rank_t x = *(const pmix_rank_t *) a, y = *(const pmix_rank_t *) b;

    return (x > y) - (x < y);
}

/* How many of a namespace's procs on this node are among a collective's
 * participants - which is how many contributions the collective's local
 * phase has to wait for from that namespace.
 *
 * Each local proc counts once, however many times the participant list
 * names it, and a wildcard names all of them whatever else the list says.
 * Counting one per list entry instead expects a contribution per mention
 * where each proc only ever makes one: a list that names a member twice
 * sets a target the participants cannot reach, and the collective never
 * leaves this server. The list is the caller's to build, nothing forbids
 * a repeat, and callers do repeat - an MPI disconnecting an
 * intracommunicator can name its group once as the local group and again
 * as the remote one - and a client of any release may send such a list,
 * so the count has to be a count of procs, not of entries.
 *
 * A rank that has been lost (pmix_server_rank_lost) is not counted,
 * whether the list names it or a wildcard does: it will not contribute.
 * The wildcard's count is nlocalprocs, which a loss already lowered; a
 * named rank is skipped here. Either way the rank goes on excluded, when
 * the caller passes one, so that if it comes back and does contribute the
 * collective can count it in then rather than count it twice.
 *
 * Returns false when the count cannot be settled yet: the namespace's
 * local proc count is not known, or the list names ranks individually and
 * not all of the namespace's local clients have registered. */
bool pmix_server_count_local_participants(const pmix_proc_t *pcs, size_t npcs,
                                          pmix_namespace_t *nptr, size_t *count,
                                          pmix_list_t *excluded)
{
    pmix_rank_info_t *rinfo;
    pmix_rank_t *named;
    size_t i, nnamed = 0;
    bool wildcard = false;

    *count = 0;
    for (i = 0; i < npcs; i++) {
        if (0 != strncmp(pcs[i].nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
            continue;
        }
        if (PMIX_RANK_WILDCARD == pcs[i].rank) {
            /* names every local proc, whatever else the list says */
            wildcard = true;
            break;
        }
        ++nnamed;
    }
    if (wildcard) {
        if (SIZE_MAX == nptr->nlocalprocs) {
            return false;
        }
        *count = nptr->nlocalprocs;
        if (NULL != excluded) {
            PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
                if (rinfo->lost) {
                    pmix_server_proclist_add(excluded, nptr->nspace, rinfo->pname.rank);
                }
            }
        }
        return true;
    }
    if (0 == nnamed) {
        return true;
    }
    if (!nptr->all_registered) {
        return false;
    }
    named = (pmix_rank_t *) malloc(nnamed * sizeof(pmix_rank_t));
    if (NULL == named) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return false;
    }
    nnamed = 0;
    for (i = 0; i < npcs; i++) {
        if (0 == strncmp(pcs[i].nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
            named[nnamed++] = pcs[i].rank;
        }
    }
    qsort(named, nnamed, sizeof(pmix_rank_t), compare_ranks);
    /* walk our procs rather than the participants, so that each is
     * counted once however many times the list names it */
    PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
        if (NULL == bsearch(&rinfo->pname.rank, named, nnamed, sizeof(pmix_rank_t),
                            compare_ranks)) {
            continue;
        }
        if (!rinfo->lost) {
            ++(*count);
        } else if (NULL != excluded) {
            pmix_server_proclist_add(excluded, nptr->nspace, rinfo->pname.rank);
        }
    }
    free(named);
    return true;
}

/* Whether every proc the list names in this namespace is on this node */
static bool all_local(const pmix_proc_t *pcs, size_t npcs, pmix_namespace_t *nptr)
{
    pmix_rank_info_t *rinfo;
    pmix_rank_t *here = NULL;
    size_t i, nhere = 0;
    bool answer = true;

    if (0 < pmix_list_get_size(&nptr->ranks)) {
        here = (pmix_rank_t *) malloc(pmix_list_get_size(&nptr->ranks) * sizeof(pmix_rank_t));
        if (NULL == here) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return false;
        }
        PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {
            here[nhere++] = rinfo->pname.rank;
        }
        qsort(here, nhere, sizeof(pmix_rank_t), compare_ranks);
    }
    for (i = 0; answer && i < npcs; i++) {
        if (0 != strncmp(pcs[i].nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
            continue;
        }
        if (PMIX_RANK_WILDCARD == pcs[i].rank) {
            answer = (nptr->nprocs == nptr->nlocalprocs);
        } else {
            answer = (NULL != here && NULL != bsearch(&pcs[i].rank, here, nhere,
                                                      sizeof(pmix_rank_t), compare_ranks));
        }
    }
    free(here);
    return answer;
}

/* Count one namespace's local participants into a tracker, once.
 *
 * pmix_server_new_tracker does this for every namespace it can see when
 * the tracker is built. A namespace it has NEVER heard of is a different
 * matter: it cannot tell "this namespace has no local procs" from "this
 * namespace has not registered yet", and it assumes the former - marking
 * the tracker non-local, counting nothing, and leaving def_complete set.
 *
 * When the assumption is wrong the collective completes short. nlocal
 * then names fewer participants than will actually call in, and
 * pmix_server_trk_complete compares a COUNT of contributions against it
 * without asking which ranks they came from - so contributions from the
 * uncounted namespace fill slots meant for ranks that have not called
 * yet. The fence goes to the host early, the stragglers' data never
 * reaches the exchange (their peers get PMIX_ERR_NOT_FOUND for keys the
 * fence was supposed to deliver), and the stragglers then land on a
 * fresh tracker that the job's next fence over the same participant set
 * merges into - flipping its collect type to PMIX_COLLECT_INVALID, which
 * is answered with PMIX_ERR_INVALID_ARG. Neither registration path
 * repairs this: both skip a tracker whose def_complete is already set.
 *
 * The contribution itself is the missing signal. A peer contributing to
 * this collective is a registered client of its namespace, so by the time
 * we are called that namespace IS known - and it can be counted exactly
 * as new_tracker would have. Being on trk->nslist is the "already
 * counted" mark, which is what _register_nspace uses for the same purpose.
 *
 * If the namespace is known but its clients are not all registered yet,
 * the count would be short again - so clear def_complete instead and
 * leave it off nslist. That hands the tracker back to the registration
 * paths, which now no longer skip it, and the next contribution retries. */
bool pmix_server_trk_count_nspace(pmix_server_trkr_t *trk, pmix_namespace_t *nptr)
{
    pmix_server_caddy_t *cd;
    pmix_nspace_caddy_t *nm;
    size_t i, addend = 0;
    bool any = false;

    if (NULL == trk || NULL == nptr || NULL == nptr->nspace || NULL == trk->pcs) {
        return true;
    }
    PMIX_LIST_FOREACH (nm, &trk->nslist, pmix_nspace_caddy_t) {
        if (0 == strcmp(nptr->nspace, nm->ns->nspace)) {
            /* counted already - the list is the ledger */
            return true;
        }
    }

    for (i = 0; i < trk->npcs; i++) {
        if (0 == strncmp(trk->pcs[i].nspace, nptr->nspace, PMIX_MAX_NSLEN)) {
            any = true;
            break;
        }
    }
    if (!any) {
        /* no participant from this namespace - nothing to record */
        return true;
    }

    /* All or nothing. A namespace is counted once, by whichever caller
     * first sees it fully registered, and is then on the list forever -
     * so a partial count here would be a permanent undercount, and a
     * second caller adding the rest would double it. */
    if (!pmix_server_count_local_participants(trk->pcs, trk->npcs, nptr, &addend,
                                              &trk->excluded)) {
        return false;
    }

    /* what this namespace contributes is now fixed; note whether any of
     * it lies off this node */
    if (trk->local && !all_local(trk->pcs, trk->npcs, nptr)) {
        trk->local = false;
    }

    nm = PMIX_NEW(pmix_nspace_caddy_t);
    if (NULL == nm) {
        /* leave it uncounted rather than record it as counted - a later
         * caller will try again */
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return false;
    }

    /* The count leaves out a rank that has been lost (it is on excluded).
     * One that contributed before it was lost is still here, on local_cbs
     * - a loss never removes a contribution - so it is counted in: left
     * out, its contribution would stand in for a participant that has not
     * called. That happens when the count could not be settled at the
     * rank's call, and it was lost before it was. */
    PMIX_LIST_FOREACH (cd, &trk->local_cbs, pmix_server_caddy_t) {
        if (NULL != cd->peer && NULL != cd->peer->info &&
            NULL != cd->peer->info->pname.nspace &&
            0 == strcmp(cd->peer->info->pname.nspace, nptr->nspace) &&
            pmix_server_proclist_remove(&trk->excluded, cd->peer->info->pname.nspace,
                                        cd->peer->info->pname.rank)) {
            ++addend;
        }
    }

    PMIX_RETAIN(nptr);
    nm->ns = nptr;
    /* the growth this count includes - see pmix_server_trk_rank_added */
    nm->grow_epoch = pmix_server_globals.grow_epoch;
    pmix_list_append(&trk->nslist, &nm->super);
    trk->nlocal += (uint32_t) addend;

    pmix_output_verbose(5, pmix_server_globals.fence_output,
                        "pmix_server_trk_count_nspace: counted %d local participants "
                        "for nspace %s (nlocal now %u)",
                        (int) addend, nptr->nspace, trk->nlocal);
    return true;
}

/* A participant is about to contribute - its caddy goes on local_cbs as
 * soon as this returns. Count its namespace in if nothing has yet, and then
 * make sure the contribution is counted exactly once.
 *
 * A rank whose earlier call is already on local_cbs is the same process
 * again - a second call on the same connection, or one made after it
 * reconnected, since every connection of a rank shares its
 * pmix_rank_info_t - and is not counted a second time (nduplicate). The
 * caddy still goes on local_cbs, and is answered with the others.
 *
 * A rank that was lost and has come back (pmix_server_rank_returned) can
 * also stand with this collective in one of two other ways:
 *
 *  - lost while the collective was waiting for it: it is on departed, and
 *    contributing now takes it off - the sum completion compares against
 *    nlocal is unchanged, and the collective does not finish on a count
 *    that includes it twice;
 *  - lost before the collective was counted: it is on excluded, and nlocal
 *    did not count it, so count it in now - otherwise its contribution
 *    stands in for a participant that has not called yet, and the
 *    collective completes without that one.
 *
 * The walk of local_cbs is linear in the contributions so far, so a
 * collective over N local ranks costs N*(N-1)/2 pointer comparisons. */
void pmix_server_trk_join(pmix_server_trkr_t *trk, pmix_peer_t *peer)
{
    pmix_server_caddy_t *cd;

    if (NULL == peer) {
        return;
    }
    pmix_server_trk_count_nspace(trk, peer->nptr);
    if (NULL == peer->info || NULL == peer->info->pname.nspace) {
        return;
    }
    if (pmix_server_proclist_remove(&trk->departed, peer->info->pname.nspace,
                                    peer->info->pname.rank)) {
        return;
    }
    if (pmix_server_proclist_remove(&trk->excluded, peer->info->pname.nspace,
                                    peer->info->pname.rank)) {
        ++trk->nlocal;
        return;
    }
    PMIX_LIST_FOREACH (cd, &trk->local_cbs, pmix_server_caddy_t) {
        if (cd->peer->info == peer->info) {
            ++trk->nduplicate;
            return;
        }
    }
}

/* The host has added a rank to a namespace whose local processes were
 * already counted - the job grew onto this node, in the growth numbered
 * epoch - or a rank counted out has come back. A collective that counted
 * the namespace before that is not changed to wait for the rank: it may
 * never make the call. It goes on excluded instead, the list
 * pmix_server_trk_join consults, so that if it does call it is counted in
 * then rather than taking the place of a participant that has not. A
 * collective counted since includes it through nlocalprocs.
 *
 * A collective that holds the rank as departed - it was lost while the
 * collective was waiting for it - counts it back in from there, and one
 * that already has the rank's contribution - it called before it was lost
 * - counts a second call as a duplicate. Neither is put on excluded as
 * well, or the rank's next call would be counted as another participant. */
static bool trk_has_contribution(pmix_server_trkr_t *trk, const pmix_proc_t *proc)
{
    pmix_server_caddy_t *cd;

    PMIX_LIST_FOREACH (cd, &trk->local_cbs, pmix_server_caddy_t) {
        if (NULL != cd->peer && NULL != cd->peer->info &&
            NULL != cd->peer->info->pname.nspace &&
            proc->rank == cd->peer->info->pname.rank &&
            0 == strncmp(proc->nspace, cd->peer->info->pname.nspace, PMIX_MAX_NSLEN)) {
            return true;
        }
    }
    return false;
}

void pmix_server_trk_rank_added(const pmix_proc_t *proc, uint32_t epoch)
{
    pmix_server_trkr_t *trk;
    pmix_nspace_caddy_t *nm;
    bool counted;
    size_t n;

    PMIX_LIST_FOREACH (trk, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        if (trk->host_called || trk->completion_fired) {
            continue;
        }
        counted = false;
        PMIX_LIST_FOREACH (nm, &trk->nslist, pmix_nspace_caddy_t) {
            if (0 == strcmp(nm->ns->nspace, proc->nspace)) {
                counted = (nm->grow_epoch < epoch);
                break;
            }
        }
        if (!counted ||
            pmix_server_proclist_has(&trk->departed, proc->nspace, proc->rank) ||
            trk_has_contribution(trk, proc)) {
            /* not counted yet, counted with the rank in it, or holding the
             * rank already */
            continue;
        }
        for (n = 0; n < trk->npcs; n++) {
            if (0 == strncmp(trk->pcs[n].nspace, proc->nspace, PMIX_MAX_NSLEN) &&
                (PMIX_RANK_WILDCARD == trk->pcs[n].rank ||
                 proc->rank == trk->pcs[n].rank)) {
                pmix_server_proclist_add(&trk->excluded, proc->nspace, proc->rank);
                break;
            }
        }
    }
}

/* An update has lowered a namespace's count of local procs, dropping n
 * procs that had not arrived - from the growth numbered epoch, or from the
 * registration's own count when epoch is 0. A collective that counted the
 * namespace at or after that growth is waiting for them, and they are not
 * coming: take them out of its count. One that counted the namespace
 * before the growth never counted them.
 *
 * Only a collective naming the whole namespace (PMIX_RANK_WILDCARD) counts
 * procs that have not arrived; one naming ranks is counted once all of
 * them are registered (pmix_server_count_local_participants), which no
 * room outstanding allows. A collective left with every participant it
 * still counts goes on as one completed by a registration does. */
void pmix_server_trk_room_dropped(const char *nspace, uint32_t epoch, size_t n)
{
    pmix_server_trkr_t *trk;
    pmix_nspace_caddy_t *nm;
    pmix_trkr_caddy_t *tcd;
    bool counted, wildcard;
    size_t i;

    PMIX_LIST_FOREACH (trk, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        if (trk->host_called || trk->completion_fired) {
            continue;
        }
        counted = false;
        PMIX_LIST_FOREACH (nm, &trk->nslist, pmix_nspace_caddy_t) {
            if (0 == strcmp(nm->ns->nspace, nspace)) {
                counted = (epoch <= nm->grow_epoch);
                break;
            }
        }
        if (!counted) {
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
        trk->nlocal -= (n < trk->nlocal) ? (uint32_t) n : trk->nlocal;
        pmix_output_verbose(5, pmix_server_globals.fence_output,
                            "pmix_server_trk_room_dropped: %lu of %s dropped (nlocal now %u)",
                            (unsigned long) n, nspace, trk->nlocal);
        if (pmix_server_trk_complete(trk)) {
            PMIX_EXECUTE_COLLECTIVE(tcd, trk, pmix_server_execute_collective);
        }
    }
}

static void fence_timeout(int sd, short args, void *cbdata)
{
    pmix_server_trkr_t *trk = (pmix_server_trkr_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    pmix_output_verbose(2, pmix_server_globals.fence_output, "ALERT: fence timeout fired");

    /* this timer has fired, so it is no longer armed. Clear the flag
     * before anything else can return: every arm leaves through a
     * different door, and one that kept the flag set would leave the
     * tracker claiming an event is pending in libevent's heap when none
     * is. */
    trk->event_active = false;

    /* a completion already driven for this tracker owns it, and its
     * handler will unlink and release it. Every hand-off deletes this
     * timer, but a timer whose event is already queued fires anyway, so
     * this is the guard that makes that harmless rather than a second
     * completion of a tracker that is about to be freed. */
    if (trk->completion_fired) {
        return;
    }

    /* With a host, the fence goes up as it stands - its timeout status and
     * the participants it has - and the host decides, knowing what every
     * server had (pmix_server_trk_expire). Without one it fails here. */
    if (PMIX_SUCCESS == pmix_server_trk_expire(trk)) {
        return;
    }

    /* execute the provided callback function with the error */
    if (NULL != trk->modexcbfunc) {
        trk->modexcbfunc(PMIX_ERR_TIMEOUT, NULL, 0, trk, NULL, NULL);
        return; // the cbfunc will have cleaned up the tracker
    }
    /* no completion function was ever attached, so tear the tracker down
     * ourselves - which means unlinking it from the collectives list first.
     * Being on that list is not a reference; releasing while still linked
     * leaves a dangling entry that the next sweep walks into. */
    pmix_list_remove_item(&pmix_server_globals.collectives, &trk->super);
    PMIX_RELEASE(trk);
}

static void _collect_job_info(int sd, short args, void *cbdata)
{
    pmix_cb_t *cbin = (pmix_cb_t*)cbdata;
    char **nspaces = NULL;
    size_t n, m, nanswered = 0;
    pmix_proc_t proc;
    pmix_cb_t cb;
    pmix_status_t ret = PMIX_SUCCESS;
    pmix_status_t rc;
    pmix_buffer_t pbkt;
    pmix_kval_t *kptr;
    pmix_byte_object_t pbo;
    pmix_namespace_t *nptr, *ns;
    pmix_rank_info_t *rinfo;
    pmix_peer_t *peer;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cbin);

    /* Find the unique nspaces that are participating. An append that
     * fails is not survivable here: the namespace it dropped would simply
     * be left out of the collection, and the caller would be handed a
     * job-info blob short one namespace with nothing to say so. */
    for (m=0; m < cbin->nprocs; m++) {
        ret = PMIx_Argv_append_unique_nosize(&nspaces, cbin->procs[m].nspace);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            goto done;
        }
    }

    if (NULL == nspaces) {
        // no procs were given, so there is nothing to collect - the
        // loop below would dereference the NULL array
        ret = PMIX_ERR_BAD_PARAM;
        goto done;
    }

    // cycle across the nspaces to collect their job info
    for (n = 0; NULL != nspaces[n]; n++) {
        // see if we have this nspace
        nptr = NULL;
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(ns->nspace, nspaces[n])) {
                nptr = ns;
                break;
            }
        }
        if (NULL == nptr) {
            // we don't know this one, so nothing we can do
            continue;
        }
        /* this is a local request, so give the gds the option
         * of returning a copy of the data, or a pointer to
         * local storage */
        PMIX_LOAD_PROCID(&proc, nspaces[n], PMIX_RANK_WILDCARD);
        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        cb.proc = &proc;
        cb.scope = PMIX_SCOPE_UNDEF;
        cb.copy = false;

        /* the fetch status is per-nspace and must not become the status of
         * the whole request: a namespace we cannot answer for is skipped
         * exactly like one we have never heard of, a few lines above. Left
         * in 'ret', it made the outcome depend on which nspace happened to
         * be last - and PMIx_server_collect_job_info only hands the buffer
         * back on success, so one unanswerable nspace discarded the job
         * info already collected for all the others */
        rc = PMIX_ERR_NOT_FOUND;
        // have any local clients registered?
        if (0 < pmix_list_get_size(&nptr->ranks)) {
            // get one of the local clients so we will
            // know its gds module
            rinfo = (pmix_rank_info_t*)pmix_list_get_first(&nptr->ranks);
            if (NULL != rinfo) {
                peer = (pmix_peer_t*)pmix_pointer_array_get_item(&pmix_server_globals.clients, rinfo->peerid);
                if (NULL != peer) {
                    PMIX_GDS_FETCH_KV(rc, peer, &cb);
                }
            }
        }
        // if we didn't find it there, try getting it
        // from our storage
        if (PMIX_SUCCESS != rc) {
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DESTRUCT(&cb);
                continue;
            }
        }

        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        /* pack the nspace name */
        PMIX_BFROPS_PACK(ret, pmix_globals.mypeer, &pbkt, &nspaces[n], 1, PMIX_STRING);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_DESTRUCT(&pbkt);
            PMIX_DESTRUCT(&cb);
            goto done;
        }
        PMIX_LIST_FOREACH (kptr, &cb.kvs, pmix_kval_t) {
            PMIX_BFROPS_PACK(ret, pmix_globals.mypeer, &pbkt, kptr, 1, PMIX_KVAL);
            if (PMIX_SUCCESS != ret) {
                PMIX_ERROR_LOG(ret);
                PMIX_DESTRUCT(&pbkt);
                PMIX_DESTRUCT(&cb);
                goto done;
            }
        }
        PMIX_DESTRUCT(&cb);


        PMIX_UNLOAD_BUFFER(&pbkt, pbo.bytes, pbo.size);
        /* accumulate into the caller's caddy (cbin), not the local cb that
         * was just destructed above and re-created each iteration - the
         * caller reads cbin->data, so packing into cb.data returned an empty
         * job-info buffer to every consumer of PMIx_server_collect_job_info */
        PMIX_BFROPS_PACK(ret, pmix_globals.mypeer, &cbin->data, &pbo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&pbo);
        if (PMIX_SUCCESS != ret) {
            PMIX_ERROR_LOG(ret);
            PMIX_DESTRUCT(&pbkt);
            goto done;
        }

        PMIX_DESTRUCT(&pbkt);
        ++nanswered;
    }

    if (0 == nanswered) {
        /* Skipping a namespace we cannot answer for is right - one bad
         * name must not discard the job info collected for the others.
         * But when that was every one of them the caller is left holding
         * an empty buffer stamped PMIX_SUCCESS, and ships it onward as
         * though it were the job info it asked for. Say so instead. */
        ret = PMIX_ERR_NOT_FOUND;
    }

done:
    PMIx_Argv_free(nspaces);
    cbin->status = ret;
    PMIX_POST_OBJECT(cbin);
    PMIX_WAKEUP_THREAD(&cbin->lock);
}

pmix_status_t PMIx_server_collect_job_info(pmix_proc_t *procs, size_t nprocs,
                                           pmix_data_buffer_t *dbuf)
{
    pmix_cb_t cb;
    pmix_byte_object_t bo;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    /* the request is threadshifted below and we then block waiting for
     * it, so there has to be a progress thread to execute it */
    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    if (NULL == procs || 0 == nprocs || NULL == dbuf) {
        return PMIX_ERR_BAD_PARAM;
    }

    // we need to threadshift this request as it accesses
    // global data
    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_server_collect_job_info"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.procs = procs;
    cb.nprocs = nprocs;
    PMIX_THREADSHIFT(&cb, _collect_job_info);
    PMIX_WAIT_THREAD(&cb.lock);

    if (PMIX_SUCCESS == cb.status) {
        PMIX_UNLOAD_BUFFER(&cb.data, bo.bytes, bo.size);
        PMIx_Data_buffer_load(dbuf, bo.bytes, bo.size);  // removes data from the byte object
    }
    rc = cb.status;
    PMIX_DESTRUCT(&cb);
    return rc;
}

/* Tell our local clients that a key has been deleted, so their own
 * copies of it go too.
 *
 * A client caches what it reads about other processes, and holds the
 * job-level data it was given at init, so removing a key from this
 * server's store is only half of it - every local client that ever
 * looked the key up still has it. This is the other half.
 *
 * Sent to every local client and tool that may be answered from what
 * this server holds of the job the key belongs to
 * (pmix_server_peer_may_use_copy), except the one that asked for the
 * deletion, which has already applied it to its own store. For a job the
 * host registered with us that is its access rule; for one we only hold
 * a copy of, the job's own processes, root, our own user and the
 * identities its holder approved. A process may have cached data of any
 * namespace it was allowed to read, so it is not restricted to the job's
 * own processes; one that never held the key simply removes nothing. A
 * process that may not read the job's data here now is not told. A job
 * we hold no namespace for is told to everyone, as
 * pmix_server_peer_may_use_copy_nspace allows a name we hold nothing
 * for.
 *
 * The notice names one process and lists its deleted keys, each with
 * its scope. A commit, and each process's part of a modex, gathers its
 * deletions between pmix_server_deleted_begin() and
 * pmix_server_deleted_end() and sends one notice to each peer, however
 * many keys it removed.
 *
 * A peer too old to know the tag never posted a receive for it, so it
 * cannot be reached this way; PMIx_Put refuses a delete against such a
 * server up front, which is where the caller learns about it.
 *
 * Note what the version test below is and is not asserting. It is a
 * proxy for "this peer posted the receive", and it is only a sound one
 * because EVERY role that can appear in this array posts it - client and
 * tool alike, through pmix_client_post_data_recvs(). It was not always
 * true: a tool posted the IOF receives and no others, so it was sent a
 * notice it could not hear, went on answering with the key it had
 * cached, and - if it served clients of its own - fed the message to its
 * own switchyard. Adding a role here would not have fixed that; posting
 * the receive did. The backstop for the next role that forgets is the
 * reserved-tag screen in pmix_server_message_handler(). */
static void send_deleted(const pmix_proc_t *proc, pmix_peer_t *skip,
                         const pmix_scope_t *scopes, char *const *keys, size_t nkeys)
{
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_peer_t *peer;
    pmix_buffer_t *msg;
    pmix_status_t rc;
    size_t k;
    int n;

    if (0 == nkeys) {
        return;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && PMIX_CHECK_NSPACE_STRICT(ns->nspace, proc->nspace)) {
            nptr = ns;
            break;
        }
    }
    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL == peer || peer == skip || peer->finalized) {
            continue;
        }
        /* a peer that predates this cannot act on it - and has no
         * receive posted for the tag either */
        if (PMIX_PEER_IS_EARLIER(peer, 7, 0, 0)) {
            continue;
        }
        /* the rule a read of the job's data here is held to */
        if (NULL != nptr && !pmix_server_peer_may_use_copy(peer, nptr)) {
            continue;
        }
        msg = PMIX_NEW(pmix_buffer_t);
        if (PMIX_UNLIKELY(NULL == msg)) {
            return;
        }
        PMIX_BFROPS_PACK(rc, peer, msg, proc, 1, PMIX_PROC);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, peer, msg, &nkeys, 1, PMIX_SIZE);
        }
        for (k = 0; PMIX_SUCCESS == rc && k < nkeys; k++) {
            PMIX_BFROPS_PACK(rc, peer, msg, &scopes[k], 1, PMIX_SCOPE);
            if (PMIX_SUCCESS == rc) {
                PMIX_BFROPS_PACK(rc, peer, msg, &keys[k], 1, PMIX_STRING);
            }
        }
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            continue;
        }
        /* Queued at once, not through PMIX_PTL_SEND_ONEWAY's extra hop: we
         * are on the progress thread, and a reply queued by what called us
         * - the fence reply after a modex - must not overtake the notice,
         * or a process told the fence is done reads the deleted key from
         * its cache */
        PMIX_PTL_SEND_ONEWAY_INLINE(rc, peer, msg, PMIX_PTL_TAG_DATA_DELETE);
        if (PMIX_SUCCESS != rc) {
            /* the peer is finalized - it has no copy left to correct */
            PMIX_RELEASE(msg);
        }
    }
}

/* The deletions gathered between pmix_server_deleted_begin() and
 * pmix_server_deleted_end(): the keys of one process, with one skip.
 * Progress thread only.
 *
 * What is gathered is sent once its keys reach PMIX_DELETED_NOTICE_BYTES,
 * and gathering starts again. One notice of a commit's every key would
 * be as large as the commit, and a message to a peer with nothing queued
 * is always taken (pmix_ptl_base_queue_full) - so a commit of very many
 * deletes would be held whole for each peer, past the bound on what a
 * peer may have queued. Notices of this size are each held to it. */
#define PMIX_DELETED_NOTICE_BYTES (1024 * 1024)

static struct {
    unsigned depth;
    pmix_proc_t proc;
    pmix_peer_t *skip;
    pmix_scope_t *scopes;
    char **keys;
    size_t nkeys;
    size_t size;
    size_t bytes;
} delbatch = {0};

static void deleted_flush(void)
{
    size_t k;

    send_deleted(&delbatch.proc, delbatch.skip, delbatch.scopes, delbatch.keys, delbatch.nkeys);
    for (k = 0; k < delbatch.nkeys; k++) {
        free(delbatch.keys[k]);
    }
    delbatch.nkeys = 0;
    delbatch.bytes = 0;
    delbatch.skip = NULL;
}

/* Add one key to what is gathered. False if there was no room, with
 * nothing added */
static bool deleted_add(const pmix_proc_t *proc, pmix_scope_t scope, const char *key,
                        pmix_peer_t *skip)
{
    pmix_scope_t *scopes;
    char **keys, *k;
    size_t size;

    if (0 < delbatch.nkeys &&
        (delbatch.skip != skip || !PMIX_CHECK_NSPACE_STRICT(delbatch.proc.nspace, proc->nspace) ||
         delbatch.proc.rank != proc->rank)) {
        deleted_flush();
    }
    if (delbatch.nkeys == delbatch.size) {
        size = (0 == delbatch.size) ? 8 : 2 * delbatch.size;
        scopes = (pmix_scope_t *) realloc(delbatch.scopes, size * sizeof(pmix_scope_t));
        if (NULL == scopes) {
            return false;
        }
        delbatch.scopes = scopes;
        keys = (char **) realloc(delbatch.keys, size * sizeof(char *));
        if (NULL == keys) {
            return false;
        }
        delbatch.keys = keys;
        delbatch.size = size;
    }
    k = strdup(key);
    if (NULL == k) {
        return false;
    }
    if (0 == delbatch.nkeys) {
        PMIX_LOAD_PROCID(&delbatch.proc, proc->nspace, proc->rank);
        delbatch.skip = skip;
    }
    delbatch.scopes[delbatch.nkeys] = scope;
    delbatch.keys[delbatch.nkeys] = k;
    delbatch.nkeys++;
    delbatch.bytes += strlen(k) + 1;
    if (PMIX_DELETED_NOTICE_BYTES <= delbatch.bytes) {
        deleted_flush();
    }
    return true;
}

void pmix_server_deleted_begin(void)
{
    delbatch.depth++;
}

void pmix_server_deleted_end(void)
{
    if (0 == delbatch.depth) {
        return;
    }
    delbatch.depth--;
    if (0 == delbatch.depth) {
        deleted_flush();
        free(delbatch.scopes);
        free(delbatch.keys);
        delbatch.scopes = NULL;
        delbatch.keys = NULL;
        delbatch.size = 0;
    }
}

void pmix_server_notify_deleted(const pmix_proc_t *proc,
                                pmix_scope_t scope,
                                const char *key,
                                pmix_peer_t *skip)
{
    char *k;

    if (NULL == proc || NULL == key) {
        return;
    }
    if (0 < delbatch.depth) {
        if (deleted_add(proc, scope, key, skip)) {
            return;
        }
        /* no room to gather it: send what was gathered, then this alone */
        deleted_flush();
    }
    k = (char *) key;
    send_deleted(proc, skip, &scope, &k, 1);
}

/* Tell our local clients that a datastore segment has been added to, so
 * they can map it and see the new data.
 *
 * The payload is opaque here: each peer's own gds module packs what THAT
 * peer needs, because only it knows what a new segment means for it and
 * which module the peer is bound to. A module with nothing to say packs
 * nothing and the peer is not written to at all.
 *
 * One-way, like the deletion notice above, and for the same reason:
 * there is nothing for the client to answer, and a client that has gone
 * away has no copy left to correct.
 *
 * The version test carries the same meaning as the one above, and rests
 * on the same thing: every role in this array posts the receive.
 *
 * Do not read the namespace filter as a screen that keeps this off a
 * tool. Two of the four callers - a session description, which spans
 * namespaces and so has no one name to give - pass NULL, and that
 * reaches every peer here; the two that do name a namespace (a revised
 * job value, in each gds module) reach a tool whenever that tool's peer
 * object carries the named nspace, which is exactly a tool registered as
 * a client of that job. What has spared a tool in practice is its gds
 * module having nothing to pack for it, which is a fact about the tool's
 * state rather than a screen. The screen is the receive it posts, above.
 */
void pmix_server_notify_gds_update(const char *nspace)
{
    pmix_peer_t *peer;
    pmix_buffer_t *msg;
    pmix_status_t rc;
    int n;

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL == peer || peer->finalized || NULL == peer->nptr) {
            continue;
        }
        if (NULL != nspace && 0 != strcmp(peer->nptr->nspace, nspace)) {
            continue;
        }
        /* a peer that predates this cannot act on it - and has no
         * receive posted for the tag either */
        if (PMIX_PEER_IS_EARLIER(peer, 7, 0, 0)) {
            continue;
        }
        msg = PMIX_NEW(pmix_buffer_t);
        if (PMIX_UNLIKELY(NULL == msg)) {
            return;
        }
        PMIX_GDS_PACK_UPDATE(rc, peer, msg);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            continue;
        }
        if (PMIX_BUFFER_IS_EMPTY(msg)) {
            /* this peer's module had nothing to add */
            PMIX_RELEASE(msg);
            continue;
        }
        PMIX_PTL_SEND_ONEWAY(rc, peer, msg, PMIX_PTL_TAG_GDS_UPDATE);
        if (PMIX_SUCCESS != rc) {
            /* the peer is finalized - it has nothing left to update */
            PMIX_RELEASE(msg);
        }
    }
}

/* The key a log entry is indexed under in modex_keys.
 *
 * Ordinarily that is the key itself, as PMIx_Check_key compares it - at
 * most PMIX_MAX_KEYLEN characters - with its terminator included, so an
 * empty key is still a key the table will take.
 *
 * PMIX_QUALIFIED_VALUE is the exception. Every qualified value travels
 * under that one key, carrying its own key and qualifiers inside, and the
 * receiving datastore keeps one value per (key, qualifiers) - so two of
 * them are not the same entry merely for sharing the outer key, and
 * replacing one with the other would drop a value nobody superseded.
 * Such an entry is indexed by its packed value instead, behind a leading
 * NUL that no ordinary key's index starts with unless it is the one-byte
 * index of the empty key. Two qualified values therefore replace one
 * another only when they are byte-for-byte the same key, qualifiers and
 * order - stricter than the receiver may be, which can only cost an
 * entry the log could have dropped, never a value it needed.
 *
 * A deletion names a key, never a qualified value, so it is indexed by
 * its key: pass a NULL value for one.
 *
 * On success *idx points either at buf (an ordinary key) or at storage
 * the caller frees through *tofree - so a non-NULL *tofree is also how the
 * caller learns the entry is a qualified value. */
static pmix_status_t modex_log_index(const char *key, pmix_value_t *value, pmix_key_t buf,
                                     const void **idx, size_t *len,
                                     char **tofree)
{
    pmix_buffer_t pbuf;
    char *bytes;
    size_t sz;
    pmix_status_t rc;

    *tofree = NULL;
    if (NULL != value && PMIX_DATA_ARRAY == value->type
        && PMIx_Check_key(key, PMIX_QUALIFIED_VALUE)) {
        PMIX_CONSTRUCT(&pbuf, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbuf, value, 1, PMIX_VALUE);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&pbuf);
            return rc;
        }
        sz = pbuf.bytes_used;
        bytes = (char *) malloc(sz + 1);
        if (NULL == bytes) {
            PMIX_DESTRUCT(&pbuf);
            return PMIX_ERR_NOMEM;
        }
        bytes[0] = '\0';
        memcpy(bytes + 1, pbuf.base_ptr, sz);
        PMIX_DESTRUCT(&pbuf);
        *idx = bytes;
        *len = sz + 1;
        *tofree = bytes;
        return PMIX_SUCCESS;
    }
    PMIX_LOAD_KEY(buf, key);
    *idx = buf;
    *len = strlen(buf) + 1;
    return PMIX_SUCCESS;
}

/* Record one committed key on a rank's modex log - or, with "deleted",
 * a tombstone for it. Called only from pmix_server_commit, which is what
 * makes the log a record of what the client has committed rather than of
 * what it has put.
 *
 * The entry holds the key and an id, not the value: the value is in our
 * datastore, where the commit has just stored it, and is read from there
 * whenever it is sent. A qualified value is the exception - the datastore
 * cannot hand it back by key - so the entry takes a reference on its kval.
 *
 * The log holds one entry per key (see modex_log_index for what "key"
 * means here), so an entry the key already has is replaced: taken off
 * the log, and the new one appended under a fresh id. Why that is sound
 * for every participant set at once is on pmix_rank_info_t. The index is
 * updated before the old entry goes, so a failure leaves the log exactly
 * as it was. A new tombstone may then be dropped at once, or push older
 * ones out - see modex_log_reclaim and modex_log_bound. */
static void modex_log_bound(pmix_rank_info_t *info);

static pmix_status_t modex_log_append(pmix_rank_info_t *info, pmix_kval_t *kv, bool deleted)
{
    pmix_modex_entry_t *e, *prev = NULL;
    pmix_key_t keybuf;
    const void *idx;
    size_t len;
    char *tofree;
    void *ptr;
    pmix_status_t rc;

    if (NULL == info || NULL == kv || NULL == kv->key) {
        return PMIX_ERR_BAD_PARAM;
    }
    rc = modex_log_index(kv->key, deleted ? NULL : kv->value, keybuf, &idx, &len, &tofree);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    if (0 == info->modex_keys.ht_capacity) {
        rc = pmix_hash_table_init(&info->modex_keys, 16);
        if (PMIX_SUCCESS != rc) {
            goto done;
        }
    }
    if (PMIX_SUCCESS == pmix_hash_table_get_value_ptr(&info->modex_keys, idx, len, &ptr)) {
        prev = (pmix_modex_entry_t *) ptr;
    }

    e = PMIX_NEW(pmix_modex_entry_t);
    if (NULL == e) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    if (NULL == tofree) {
        e->key = strdup(kv->key);
        if (NULL == e->key) {
            PMIX_RELEASE(e);
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
    } else {
        PMIX_RETAIN(kv);
        e->kv = kv;
    }
    rc = pmix_hash_table_set_value_ptr(&info->modex_keys, idx, len, e);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(e);
        goto done;
    }
    e->deleted = deleted;
    e->id = ++info->modex_next_id;
    pmix_list_append(&info->modex_log, &e->super);
    if (deleted) {
        ++info->modex_ntomb;
    }

    if (NULL != prev) {
        if (prev->deleted) {
            --info->modex_ntomb;
        }
        pmix_list_remove_item(&info->modex_log, &prev->super);
        PMIX_RELEASE(prev);
    }
    if (deleted) {
        /* Only the new tombstone can have become droppable, and only when
         * the rank holds no marks: every mark is below its id. So there is
         * no walk here - modex_log_reclaim runs when a mark moves or goes.
         * (With no marks the log already holds no other tombstone.) */
        if (0 == pmix_list_get_size(&info->modex_marks)) {
            (void) pmix_hash_table_remove_value_ptr(&info->modex_keys, idx, len);
            pmix_list_remove_item(&info->modex_log, &e->super);
            PMIX_RELEASE(e);
            --info->modex_ntomb;
            info->modex_dropped = true;
        }
        modex_log_bound(info);
    }

done:
    free(tofree);
    return rc;
}

/* Drop every tombstone each of the rank's marks has passed - every one,
 * when it has no marks. A set with a mark at or above a tombstone has
 * been sent it; a set with no mark is sent the rank's data as it stands,
 * and once a tombstone has gone that contribution is flagged complete
 * (modex_dropped) so its receivers drop what it does not carry. Either
 * way nobody still needs the tombstone. The log is in id order, so the
 * walk stops at the first entry above the lowest mark. */
static void modex_log_reclaim(pmix_rank_info_t *info)
{
    pmix_modex_entry_t *e, *nxt;
    pmix_modex_mark_t *m;
    uint64_t low = UINT64_MAX;
    pmix_key_t keybuf;

    if (0 == info->modex_ntomb) {
        return;
    }
    PMIX_LIST_FOREACH (m, &info->modex_marks, pmix_modex_mark_t) {
        if (m->watermark < low) {
            low = m->watermark;
        }
    }
    PMIX_LIST_FOREACH_SAFE (e, nxt, &info->modex_log, pmix_modex_entry_t) {
        if (e->id > low) {
            break;
        }
        if (!e->deleted) {
            continue;
        }
        /* a tombstone is always indexed by its plain key */
        PMIX_LOAD_KEY(keybuf, e->key);
        (void) pmix_hash_table_remove_value_ptr(&info->modex_keys, keybuf, strlen(keybuf) + 1);
        pmix_list_remove_item(&info->modex_log, &e->super);
        PMIX_RELEASE(e);
        --info->modex_ntomb;
        info->modex_dropped = true;
    }
}

/* Hold the rank to no more tombstones than it has live keys, and never
 * fewer than PMIX_MODEX_MIN_TOMBSTONES. A set that stops fencing keeps its
 * mark until enough others push it out, and its mark holds every
 * tombstone above it, so a rank deleting key after key would otherwise
 * keep them all. Past the bound the mark furthest behind goes, which
 * costs that set a complete contribution if it ever fences again, and
 * the tombstones only it was holding go with it. */
static void modex_log_bound(pmix_rank_info_t *info)
{
    pmix_modex_mark_t *m, *lowest;
    size_t nlive, cap;

    while (0 < info->modex_ntomb) {
        nlive = pmix_list_get_size(&info->modex_log) - info->modex_ntomb;
        cap = (nlive > PMIX_MODEX_MIN_TOMBSTONES) ? nlive : PMIX_MODEX_MIN_TOMBSTONES;
        if (info->modex_ntomb <= cap) {
            return;
        }
        lowest = NULL;
        PMIX_LIST_FOREACH (m, &info->modex_marks, pmix_modex_mark_t) {
            if (NULL == lowest || m->watermark < lowest->watermark) {
                lowest = m;
            }
        }
        if (NULL != lowest) {
            pmix_list_remove_item(&info->modex_marks, &lowest->super);
            PMIX_RELEASE(lowest);
        }
        /* with no marks left this drops every tombstone, so the loop
         * always ends */
        modex_log_reclaim(info);
    }
}

/* The mark for one participant set, or NULL if the rank holds none. */
static pmix_modex_mark_t *modex_mark_find(pmix_rank_info_t *info, uint64_t sig)
{
    pmix_modex_mark_t *m;

    PMIX_LIST_FOREACH (m, &info->modex_marks, pmix_modex_mark_t) {
        if (m->sig == sig) {
            return m;
        }
    }
    return NULL;
}

/* The mark for one participant set, created at watermark 0 - "this set
 * has seen nothing" - the first time we contribute to that set.
 *
 * The list is kept most recently used first, and held to
 * pmix_server_max_modex_marks entries by dropping from the tail. Forgetting
 * a mark is always sound: a set with no mark is sent the rank's whole log,
 * which is one entry per key, and the receiver keeps the last value it is
 * sent for a key - so the cost is a resend of data that set already has,
 * never a short contribution. A tombstone only the forgotten mark was
 * holding can then go, and that is sound for the same reason: the set's
 * next contribution starts from nothing, flagged complete. Nor does it matter
 * if the set has a fence in flight: its completion finds no mark and
 * leaves it so (pmix_server_modex_contributed), so the set's next fence
 * starts from nothing too.
 *
 * The mark returned is at the head, so the trim never takes it, and no
 * caller holds one across another call here for the same rank. */
static pmix_modex_mark_t *modex_mark_get(pmix_rank_info_t *info, uint64_t sig)
{
    pmix_modex_mark_t *m;
    pmix_list_item_t *item;

    m = modex_mark_find(info, sig);
    if (NULL != m) {
        if (&m->super != pmix_list_get_first(&info->modex_marks)) {
            pmix_list_remove_item(&info->modex_marks, &m->super);
            pmix_list_prepend(&info->modex_marks, &m->super);
        }
        return m;
    }
    m = PMIX_NEW(pmix_modex_mark_t);
    if (NULL == m) {
        return NULL;
    }
    m->sig = sig;
    m->watermark = 0;
    pmix_list_prepend(&info->modex_marks, &m->super);
    while (0 < pmix_server_globals.max_modex_marks &&
           pmix_list_get_size(&info->modex_marks) > pmix_server_globals.max_modex_marks) {
        item = pmix_list_remove_last(&info->modex_marks);
        if (NULL == item) {
            break;
        }
        PMIX_RELEASE(item);
    }
    /* No reclaim here: the new mark is at 0 and holds every tombstone.
     * Those the forgotten mark held go when this one advances. */
    return m;
}

static uint64_t participant_signature(const pmix_proc_t *procs, size_t nprocs)
{
    uint64_t h = PMIX_FNV1A64_INIT;
    size_t n, i;

#define PMIX_SIG_BYTE(b)                            \
    do {                                            \
        unsigned char _c = (unsigned char) (b);     \
        h = pmix_fnv1a64(h, &_c, 1);                \
    } while (0)

    for (i = 0; i < sizeof(nprocs); i++) {
        PMIX_SIG_BYTE((nprocs >> (8 * i)) & 0xff);
    }
    if (NULL == procs) {
        return h;
    }
    for (n = 0; n < nprocs; n++) {
        /* the name and its terminator */
        h = pmix_fnv1a64(h, procs[n].nspace, strlen(procs[n].nspace) + 1);
        for (i = 0; i < sizeof(pmix_rank_t); i++) {
            PMIX_SIG_BYTE((procs[n].rank >> (8 * i)) & 0xff);
        }
    }
#undef PMIX_SIG_BYTE
    return h;
}

/* Record that every local participant's contribution has been delivered,
 * so the next one can carry only what changes from here.
 *
 * Call this only for a fence that has COMPLETED SUCCESSFULLY - from
 * _mdxcbfunc, once the payload is stored. Every earlier point is too
 * early, because the data can still be lost after it:
 *
 * - pmix_server_collect_data runs before the up-call, and its caller has
 *   arms that discard the bucket (collect_data failing, the host refusing
 *   the request, fail_collective).
 * - the host accepting the bucket is not delivery either. A host may
 *   still end the collective without delivering anything - on a
 *   PMIX_TIMEOUT, or when it loses a participant - and it did so on every
 *   daemon at once. Stamping at acceptance marked that data as sent to a
 *   set that never received it, so every later fence over the same set
 *   sent only what was newer, and the lost values were never sent again:
 *   a PMIx_Get for them with PMIX_OPTIONAL could not succeed for the life
 *   of the job.
 *
 * Nothing is lost by waiting: a failed fence leaves the mark where it
 * was, and the next fence over the set resends from there.
 *
 * Each caddy carries how far collect_data packed its rank for THIS fence
 * (modex_upto), rather than the rank keeping one scratch value - a rank
 * can be in two fences over different sets at once, and a per-rank
 * scratch would be overwritten by the second collection before the first
 * completes. A mark only ever moves forward, so a rank's second caddy
 * (which collect_data skips, leaving 0) and a repeated stamp are both
 * no-ops. */
void pmix_server_modex_contributed(pmix_server_trkr_t *trk)
{
    pmix_server_caddy_t *scd;
    pmix_rank_info_t *info;
    pmix_modex_mark_t *mark;
    uint64_t sig;

    if (PMIX_COLLECT_YES != trk->collect_type) {
        return;
    }
    sig = participant_signature(trk->pcs, trk->npcs);
    PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
        info = scd->peer->info;
        if (NULL == info) {
            continue;
        }
        /* Only a mark the collection made, or found, is moved. One that
         * has been dropped since - pushed out by other sets, or by the
         * tombstone bound - stays dropped: the tombstones it held may be
         * gone, so the set's next contribution has to start from nothing
         * rather than from here. */
        mark = modex_mark_find(info, sig);
        if (NULL == mark) {
            continue;
        }
        /* Advance to precisely what collect_data packed, not to the log's
         * current end: anything appended since is owed to this set, and
         * stamping it as sent would lose it. */
        if (mark->watermark < scd->modex_upto) {
            mark->watermark = scd->modex_upto;
            modex_log_reclaim(info);
        }
    }
}

/* Where a contribution reads its values: what the rank posted for other
 * nodes, at PMIX_REMOTE scope - its PMIX_REMOTE and PMIX_GLOBAL values.
 * pmix_server_commit stored them in our datastore, and for a namespace
 * served by gds/shmem3 a fence since may have moved the PMIX_GLOBAL ones
 * to its local chain, so the read is pmix_gds_base_fetch_committed().
 *
 * A keyed fetch scans the rank's stored values, so a contribution of many
 * entries is read with one fetch of everything the rank holds, indexed by
 * key; a few entries are read one fetch each, which is cheaper than
 * copying every value the rank holds. Either way the values stay on
 * "kvs" until modex_values_done. */
#define PMIX_MODEX_BULK_READ 16

typedef struct {
    pmix_rank_info_t *info;
    pmix_proc_t proc;
    pmix_list_t kvs;
    pmix_hash_table_t bykey;
    bool bulk;
} modex_values_t;

static pmix_status_t modex_values_start(modex_values_t *mv, pmix_rank_info_t *info,
                                        size_t nentries)
{
    pmix_kval_t *kv;
    pmix_key_t keybuf;
    pmix_cb_t cb;
    pmix_status_t rc;

    mv->info = info;
    PMIX_LOAD_PROCID(&mv->proc, info->pname.nspace, info->pname.rank);
    PMIX_CONSTRUCT(&mv->kvs, pmix_list_t);
    PMIX_CONSTRUCT(&mv->bykey, pmix_hash_table_t);
    mv->bulk = (PMIX_MODEX_BULK_READ < nentries);
    if (!mv->bulk) {
        return PMIX_SUCCESS;
    }
    rc = pmix_hash_table_init(&mv->bykey, nentries);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &mv->proc;
    cb.key = NULL;
    cb.scope = PMIX_REMOTE;
    cb.copy = true;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    cb.proc = NULL;
    pmix_list_join(&mv->kvs, pmix_list_get_end(&mv->kvs), &cb.kvs);
    PMIX_DESTRUCT(&cb);
    if (PMIX_ERR_NOMEM == rc) {
        return rc;
    }
    /* each plain key once; a qualified value comes back under
     * PMIX_QUALIFIED_VALUE and is not read from here */
    PMIX_LIST_FOREACH (kv, &mv->kvs, pmix_kval_t) {
        if (NULL == kv->key || NULL == kv->value ||
            PMIx_Check_key(kv->key, PMIX_QUALIFIED_VALUE)) {
            continue;
        }
        PMIX_LOAD_KEY(keybuf, kv->key);
        rc = pmix_hash_table_set_value_ptr(&mv->bykey, keybuf, strlen(keybuf) + 1, kv);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

static void modex_values_done(modex_values_t *mv)
{
    PMIX_LIST_DESTRUCT(&mv->kvs);
    PMIX_DESTRUCT(&mv->bykey);
}

/* The value a live log entry stands for, or PMIX_ERR_NOT_FOUND. */
static pmix_status_t modex_values_get(modex_values_t *mv, pmix_modex_entry_t *e,
                                      pmix_kval_t **kv)
{
    pmix_key_t keybuf;
    pmix_cb_t cb;
    pmix_status_t rc;
    void *ptr;

    *kv = NULL;
    if (mv->bulk) {
        /* both sides as a pmix_key_t, which is how a key is stored */
        PMIX_LOAD_KEY(keybuf, e->key);
        if (PMIX_SUCCESS != pmix_hash_table_get_value_ptr(&mv->bykey, keybuf,
                                                          strlen(keybuf) + 1, &ptr)) {
            return PMIX_ERR_NOT_FOUND;
        }
        *kv = (pmix_kval_t *) ptr;
        return PMIX_SUCCESS;
    }
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &mv->proc;
    cb.key = e->key;
    cb.scope = PMIX_REMOTE;
    cb.copy = true;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    cb.key = NULL;
    cb.proc = NULL;
    if (PMIX_SUCCESS == rc) {
        *kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (pmix_list_get_end(&cb.kvs) == (pmix_list_item_t *) *kv || NULL == (*kv)->value) {
            *kv = NULL;
            rc = PMIX_ERR_NOT_FOUND;
        }
    }
    /* kept, so the caller may use *kv until modex_values_done */
    pmix_list_join(&mv->kvs, pmix_list_get_end(&mv->kvs), &cb.kvs);
    PMIX_DESTRUCT(&cb);
    return rc;
}

/* Pack one log entry into a contribution: a qualified value as it was
 * committed, a live key with its value read from our datastore, and a
 * tombstone - or a live key the datastore no longer holds - as the key
 * with a PMIX_UNDEF value, which the receiver reads as "gone". */
static pmix_status_t modex_entry_pack(modex_values_t *mv, pmix_modex_entry_t *e,
                                      pmix_buffer_t *buf)
{
    pmix_kval_t tomb, *kv;
    pmix_value_t undef;
    pmix_status_t rc;

    if (NULL != e->kv) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, e->kv, 1, PMIX_KVAL);
        return rc;
    }
    if (!e->deleted) {
        rc = modex_values_get(mv, e, &kv);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, kv, 1, PMIX_KVAL);
            return rc;
        }
        if (PMIX_ERR_NOMEM == rc) {
            return rc;
        }
    }
    PMIX_VALUE_CONSTRUCT(&undef); // PMIX_UNDEF: "gone"
    PMIX_CONSTRUCT(&tomb, pmix_kval_t);
    tomb.key = e->key;
    tomb.value = &undef;
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &tomb, 1, PMIX_KVAL);
    tomb.key = NULL;
    tomb.value = NULL;
    PMIX_DESTRUCT(&tomb);
    return rc;
}

/* Build one process's contribution to a connect or group operation from
 * its modex log: a PMIX_PROC_INFO_ARRAY led by the contributor's PMIX_PROCID,
 * optionally followed by the PMIX_DATA_SCOPE its values are to be stored at
 * (the group paths carry that element; connect does not), and then the
 * values themselves.
 *
 * Unlike a fence, this wants the process's data *as it now stands* rather
 * than what has changed - the peers being joined have seen none of it. The
 * log already holds only each key's newest entry (see modex_log_append), so
 * that is every entry except the tombstones: a key whose newest commit
 * deleted it is left out entirely. Passing a tombstone on would not do - the
 * receiving parsers store what they are given, and would store it as a
 * value.
 *
 * The log says which keys, and the datastore supplies their values, so only
 * what the client has committed can be shared. Data staged with PMIx_Put and not yet committed
 * has not been made public, and is not ours to circulate.
 *
 * PMIX_QUALIFIED_VALUE is skipped, matching what the client-side assembly
 * this replaces did with reserved keys generally. It is now the only
 * reserved key that can reach a log at all, since PMIx_Put drops the rest.
 *
 * Sets *have_data false and leaves xfer untouched when the process has
 * nothing to contribute; that is not an error. */
pmix_status_t pmix_server_build_proc_info(pmix_rank_info_t *info,
                                          bool include_scope,
                                          pmix_info_t *xfer,
                                          bool *have_data)
{
    pmix_modex_entry_t *e;
    pmix_kval_t *kv;
    modex_values_t mv;
    pmix_data_array_t darray;
    pmix_scope_t scope = PMIX_REMOTE;
    pmix_status_t rc;
    pmix_proc_t procid;
    void *ilist;
    bool found = false;

    *have_data = false;
    if (NULL == info) {
        return PMIX_SUCCESS;
    }
    /* pmix_rank_info_t carries a pmix_name_t, whose nspace is a pointer -
     * a pmix_proc_t holds the name inline, so it has to be built rather
     * than pointed at */
    PMIX_LOAD_PROCID(&procid, info->pname.nspace, info->pname.rank);

    ilist = PMIx_Info_list_start();
    if (NULL == ilist) {
        return PMIX_ERR_NOMEM;
    }
    /* who this is from, and - for the group paths - where it is to land */
    rc = PMIx_Info_list_add(ilist, PMIX_PROCID, &procid, PMIX_PROC);
    if (PMIX_SUCCESS == rc && include_scope) {
        rc = PMIx_Info_list_add(ilist, PMIX_DATA_SCOPE, &scope, PMIX_SCOPE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_list_release(ilist);
        return rc;
    }

    rc = modex_values_start(&mv, info, pmix_list_get_size(&info->modex_log));
    if (PMIX_SUCCESS != rc) {
        modex_values_done(&mv);
        PMIx_Info_list_release(ilist);
        return rc;
    }
    PMIX_LIST_FOREACH (e, &info->modex_log, pmix_modex_entry_t) {
        /* The log holds only the newest entry for each key, so the
         * process's data as it stands is every entry that is not a
         * tombstone - and a qualified value, the only entry with no key
         * of its own, is skipped as it always was */
        if (e->deleted || NULL == e->key || PMIx_Check_reserved_key(e->key)) {
            continue;
        }
        rc = modex_values_get(&mv, e, &kv);
        if (PMIX_SUCCESS != rc) {
            if (PMIX_ERR_NOMEM == rc) {
                modex_values_done(&mv);
                PMIx_Info_list_release(ilist);
                return rc;
            }
            /* not in our datastore: nothing to share */
            continue;
        }
        rc = PMIx_Info_list_add_value_unique(ilist, e->key, kv->value, true);
        if (PMIX_SUCCESS != rc) {
            modex_values_done(&mv);
            PMIx_Info_list_release(ilist);
            return rc;
        }
        found = true;
    }
    modex_values_done(&mv);

    if (!found) {
        PMIx_Info_list_release(ilist);
        return PMIX_SUCCESS;
    }
    rc = PMIx_Info_list_convert(ilist, &darray);
    PMIx_Info_list_release(ilist);
    if (PMIX_SUCCESS != rc) {
        /* the conversion creates the array before it fills it, so a
         * failure partway still leaves it ours to release */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        return rc;
    }
    rc = PMIx_Info_load(xfer, PMIX_PROC_INFO_ARRAY, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    *have_data = true;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_collect_data(pmix_server_trkr_t *trk,
                                       pmix_buffer_t *buf)
{
    pmix_buffer_t bucket, bkt, *pbkt = NULL;
    pmix_modex_entry_t *ment;
    pmix_modex_mark_t *mark;
    pmix_byte_object_t bo, outbo;
    pmix_server_caddy_t *scd;
    pmix_proc_t pcs;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_list_t rank_blobs;
    rank_blob_t *blob;
    uint8_t blob_info_byte, blob_flags;
    modex_values_t mv;
    size_t nsend;
    bool compressed;
    pmix_list_t pnames;
    pmix_namelist_t *pn;
    bool found;
    uint64_t sig;

    PMIX_CONSTRUCT(&bucket, pmix_buffer_t);

    if (PMIX_COLLECT_YES == trk->collect_type) {
       pmix_output_verbose(2, pmix_server_globals.fence_output,
                           "fence - assembling data");

        /* Every contribution is bounded by what the receiving
         * participant set has already been sent, so there is one path
         * here and it is correct for every set independently. */
        sig = participant_signature(trk->pcs, trk->npcs);

        PMIX_CONSTRUCT(&rank_blobs, pmix_list_t);
        PMIX_CONSTRUCT(&pnames, pmix_list_t);
        PMIX_LIST_FOREACH (scd, &trk->local_cbs, pmix_server_caddy_t) {
            /* Contribute each participating rank once. A rank can have two
             * caddies here - a second non-blocking call, or a call made
             * again after it reconnected - and both name its one
             * pmix_rank_info_t, so would otherwise have that rank's remote
             * data fetched and packed into the bucket twice. Identity of
             * the rank_info's pname is the test, exactly as the per-rank
             * accounting in the tracker engine uses it. */
            found = false;
            PMIX_LIST_FOREACH (pn, &pnames, pmix_namelist_t) {
                if (pn->pname == &scd->peer->info->pname) {
                    found = true;
                    break;
                }
            }
            if (found) {
                continue;
            }
            pn = PMIX_NEW(pmix_namelist_t);
            if (NULL == pn) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                rc = PMIX_ERR_NOMEM;
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                goto cleanup;
            }
            pn->pname = &scd->peer->info->pname;
            pmix_list_append(&pnames, &pn->super);
            /* get any remote contribution - note that there
             * may not be a contribution */
            PMIX_LOAD_PROCID(&pcs, scd->peer->info->pname.nspace, scd->peer->info->pname.rank);
            pbkt = PMIX_NEW(pmix_buffer_t);
            if (NULL == pbkt) {
                /* the pack below screens a NULL buffer, but its error arm
                 * then releases it - so catch this here */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                rc = PMIX_ERR_NOMEM;
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                goto cleanup;
            }
            /* pack the rank */
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, pbkt, &pcs, 1, PMIX_PROC);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                PMIX_RELEASE(pbkt);
                goto cleanup;
            }
            /* Everything this rank has committed above the mark for
             * this participant set - the whole log the first time we
             * contribute to it, which is each key's newest value plus a
             * tombstone for each key deleted, and only what has been
             * committed since on every later fence over the same set,
             * one entry per key however often it was committed in
             * between. A set that has never
             * been fenced over therefore gets all of it, which is what
             * closes the gap two sub-communicators would otherwise leave.
             *
             * The mark is not moved here: the advance waits until the
             * fence has completed successfully - see
             * pmix_server_modex_contributed.
             *
             * An empty selection is a legitimate answer, and the receiver
             * reads a proc with no kvals as "nothing new from this rank". */
            mark = modex_mark_get(scd->peer->info, sig);
            if (NULL == mark) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                rc = PMIX_ERR_NOMEM;
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                PMIX_RELEASE(pbkt);
                goto cleanup;
            }
            /* Then how to read it. A set starting from nothing, from a
             * rank that has dropped a tombstone, cannot be told every key
             * the rank deleted - so it is told that this is all of the
             * rank's data, and drops whatever else it holds for it. */
            blob_flags = (0 == mark->watermark && scd->peer->info->modex_dropped)
                             ? PMIX_GDS_MODEX_COMPLETE : 0;
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, pbkt, &blob_flags, 1, PMIX_UINT8);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                PMIX_RELEASE(pbkt);
                goto cleanup;
            }
            nsend = 0;
            PMIX_LIST_FOREACH (ment, &scd->peer->info->modex_log, pmix_modex_entry_t) {
                if (ment->id > mark->watermark) {
                    ++nsend;
                }
            }
            rc = modex_values_start(&mv, scd->peer->info, nsend);
            PMIX_LIST_FOREACH (ment, &scd->peer->info->modex_log, pmix_modex_entry_t) {
                if (PMIX_SUCCESS != rc) {
                    break;
                }
                if (ment->id <= mark->watermark) {
                    continue;
                }
                rc = modex_entry_pack(&mv, ment, pbkt);
            }
            modex_values_done(&mv);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                PMIX_RELEASE(pbkt);
                goto cleanup;
            }
            scd->modex_upto = scd->peer->info->modex_next_id;
            blob = PMIX_NEW(rank_blob_t);
            if (NULL == blob) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_LIST_DESTRUCT(&pnames);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                PMIX_RELEASE(pbkt);
                rc = PMIX_ERR_NOMEM;
                goto cleanup;
            }
            blob->buf = pbkt;
            pmix_list_append(&rank_blobs, &blob->super);
            pbkt = NULL;
        }
        PMIX_LIST_DESTRUCT(&pnames);
        /* mark the collection type so we can check on the
         * receiving end that all participants did the same. Note
         * that if the receiving end thinks that the collect flag
         * is false, then store_modex will not be called on that
         * node and this information (and the flag) will be ignored,
         * meaning that no error is generated! */
        blob_info_byte = PMIX_COLLECT_YES;
        /* pack the modex blob info byte - check it, as the blob packs
         * below would otherwise overwrite the failure and ship a bucket
         * whose first byte is a rank blob rather than the collect type */
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bucket, &blob_info_byte, 1, PMIX_BYTE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_LIST_DESTRUCT(&rank_blobs);
            goto cleanup;
        }

        /* pack the collected blobs of processes */
        PMIX_LIST_FOREACH (blob, &rank_blobs, rank_blob_t) {
            /* extract the blob */
            PMIX_UNLOAD_BUFFER(blob->buf, bo.bytes, bo.size);
            /* the payload now belongs to bo, so release the emptied
             * buffer object - the list destructor skips it once cleared */
            PMIX_RELEASE(blob->buf);
            blob->buf = NULL;
            /* pack the returned blob */
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bucket, &bo, 1, PMIX_BYTE_OBJECT);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo); // releases the data
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_LIST_DESTRUCT(&rank_blobs);
                goto cleanup;
            }
        }
        PMIX_LIST_DESTRUCT(&rank_blobs);

    } else {
        /* mark the collection type so we can check on the
         * receiving end that all participants did the same.
         * Don't do it for non-debug mode so we don't unnecessarily
         * send the collection bucket. The mdxcbfunc in the
         * server only calls store_modex if the local collect
         * flag is set to true. In debug mode, this check will
         * cause the store_modex function to see that this node
         * thought the collect flag was not set, and therefore
         * generate an error */
        blob_info_byte= PMIX_COLLECT_NO;
        /* pack the modex blob info byte */
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bucket, &blob_info_byte, 1, PMIX_BYTE);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }

    if (!PMIX_BUFFER_IS_EMPTY(&bucket)) {
        /* because the remote servers have to unpack things
         * in chunks, we have to pack the bucket as a single
         * byte object to allow remote unpack */
        PMIX_UNLOAD_BUFFER(&bucket, bo.bytes, bo.size);
        // compress the data
        if (pmix_compress.compress((uint8_t*)bo.bytes, bo.size, (uint8_t**)&outbo.bytes, &outbo.size)) {
            compressed = true;
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
            bo.bytes = outbo.bytes;
            bo.size = outbo.size;
        } else {
            compressed = false;
        }
        // need to get the compressed flag inside the byte object we pass along
        PMIX_CONSTRUCT(&bkt, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bkt, &compressed, 1, PMIX_BOOL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
            PMIX_DESTRUCT(&bkt);
            goto cleanup;
        }
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &bkt, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo); // releases the data
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&bkt);
            goto cleanup;
        }
        // now transfer to final buffer
        PMIX_UNLOAD_BUFFER(&bkt, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo); // releases the data
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        /* the unload above emptied it, so this only balances the
         * construct - but destruct it on every path, not just the
         * failing one */
        PMIX_DESTRUCT(&bkt);
    }

cleanup:
    PMIX_DESTRUCT(&bucket);
    return rc;
}

pmix_status_t pmix_server_fence(pmix_server_caddy_t *cd, pmix_buffer_t *buf,
                                pmix_modex_cbfunc_t modexcbfunc)
{
    int32_t cnt;
    pmix_status_t rc;
    size_t nprocs;
    pmix_proc_t *procs = NULL;
    bool collect_data = false;
    pmix_server_trkr_t *trk;
    char *data = NULL;
    size_t sz = 0;
    pmix_buffer_t bucket;
    pmix_info_t *info = NULL;
    size_t ninfo = 0, ninf, n, nstrip;
    uint32_t tmo;
    struct timeval tv = {0, 0};

    pmix_output_verbose(2, pmix_server_globals.fence_output,
                        "recvd FENCE");

    /* unpack the number of procs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    pmix_output_verbose(2, pmix_server_globals.fence_output,
                        "recvd fence from %s with %d procs",
                        PMIX_PEER_PRINT(cd->peer), (int) nprocs);
    /* there must be at least one as the client has to at least
     * provide their own namespace, and the buffer must hold that many
     * packed procs. The qsort and the free below walk this count */
    cnt = nprocs;
    if (nprocs < 1 || !pmix_bfrop_count_fits(buf, nprocs, PMIX_PROC)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* create space for the procs */
    PMIX_PROC_CREATE(procs, nprocs);
    if (NULL == procs) {
        return PMIX_ERR_NOMEM;
    }
    /* unpack the procs */
    cnt = nprocs;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, procs, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* a participant may be named as a group we hold - see
     * pmix_server_grpmbr.c */
    rc = pmix_server_grp_expand_procs(&procs, &nprocs);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* the requester must be one of the participants. The client library
     * checks this too, except when it relies on us for its groups */
    if (!pmix_server_grp_is_participant(cd->peer, procs, nprocs)) {
        rc = PMIX_ERR_NOT_A_MEMBER;
        goto cleanup;
    }
    /* sort the array */
    qsort(procs, nprocs, sizeof(pmix_proc_t), pmix_util_compare_proc);

    /* unpack the number of provided info structs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &ninf, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        goto cleanup;
    }
    /* two slots are seeded at info[ninf] and info[ninf+1] before
     * anything is unpacked, so check the count here: the buffer must
     * hold that many packed infos */
    cnt = ninf;
    if (!pmix_bfrop_count_fits(buf, ninf, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    ninfo = ninf + 2;
    PMIX_INFO_CREATE(info, ninfo);
    if (NULL == info) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_PROC_FREE(procs, nprocs);
        return PMIX_ERR_NOMEM;
    }
    /* store the default response */
    rc = PMIX_SUCCESS;
    PMIX_INFO_LOAD(&info[ninf+1], PMIX_LOCAL_COLLECTIVE_STATUS, &rc, PMIX_STATUS);
    PMIX_INFO_LOAD(&info[ninf], PMIX_SORTED_PROC_ARRAY, NULL, PMIX_BOOL);
    if (0 < ninf) {
        /* unpack the info */
        cnt = ninf;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_INFO_FREE(info, ninfo);
            goto cleanup;
        }
        /* a collective is made for all of its participants, not for
         * one requester, so it carries no requester's identity - nor a
         * collective status but the one seeded above */
        nstrip = pmix_server_strip_collective_keys(info, ninf, ninfo);
        ninf -= nstrip;
        ninfo -= nstrip;
        /* see if we are to collect data or enforce a timeout - we don't internally care
         * about any other directives */
        for (n = 0; n < ninf; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_COLLECT_DATA)) {
                collect_data = PMIX_INFO_TRUE(&info[n]);
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_TIMEOUT)) {
                /* convert through a uint32_t of its own: the accessor
                 * writes exactly the width of the requested type, so
                 * handing it the address of a wider time_t would fill only
                 * half the field - the wrong half on a big-endian host */
                rc = PMIx_Value_get_number(&info[n].value, &tmo, PMIX_UINT32);
                if (PMIX_SUCCESS != rc) {
                    PMIX_PROC_FREE(procs, nprocs);
                    PMIX_INFO_FREE(info, ninfo);
                    return rc;
                }
                tv.tv_sec = tmo;
            }
        }
    }

    /* find/create the local tracker for this operation */
    if (NULL == (trk = pmix_server_get_tracker(NULL, procs, nprocs, PMIX_FENCENB_CMD))) {
        /* If no tracker was found - create and initialize it once */
        if (NULL == (trk = pmix_server_new_tracker(NULL, procs, nprocs, PMIX_FENCENB_CMD))) {
            /* only if a bozo error occurs. Do NOT drive opcbfunc here: it
             * releases the caddy and answers the client, and we then return
             * an error, so the switchyard would release the same caddy and
             * answer the same client a second time. Returning the error on
             * its own is what keeps the client from hanging. */
            PMIX_ERROR_LOG(PMIX_ERROR);
            rc = PMIX_ERROR;
            PMIX_INFO_FREE(info, ninfo);
            goto cleanup;
        }
        trk->type = PMIX_FENCENB_CMD;
        trk->modexcbfunc = modexcbfunc;
        /* mark if they want the data back */
        if (collect_data) {
            trk->collect_type = PMIX_COLLECT_YES;
        } else {
            trk->collect_type = PMIX_COLLECT_NO;
        }
    } else {
        switch (trk->collect_type) {
        case PMIX_COLLECT_NO:
            if (collect_data) {
                trk->collect_type = PMIX_COLLECT_INVALID;
            }
            break;
        case PMIX_COLLECT_YES:
            if (!collect_data) {
                trk->collect_type = PMIX_COLLECT_INVALID;
            }
            break;
        default:
            break;
        }
    }

    /* already handed to the host after it ran out of time: this caller
     * missed the deadline - see pmix_server_trk_expire */
    if (trk->expired) {
        PMIX_INFO_FREE(info, ninfo);
        rc = PMIX_ERR_TIMEOUT;
        goto cleanup;
    }

    /* we only save the info structs from the first caller
     * who provides them - it is a user error to provide
     * different values from different participants */
    if (NULL == trk->info) {
        trk->info = info;
        trk->ninfo = ninfo;
    } else {
        /* cleanup */
        PMIX_INFO_FREE(info, ninfo);
        info = NULL;
        ninfo = 0;
    }

    /* add this contributor to the tracker so they get
     * notified when we are done. Count its namespace first, in case the
     * tracker was built before we had heard of it - see
     * pmix_server_trk_join. */
    pmix_server_trk_join(trk, cd->peer);
    pmix_list_append(&trk->local_cbs, &cd->super);
    /* if a timeout was specified, set it */
    if (0 < tv.tv_sec && !trk->event_active) {
        PMIX_THREADSHIFT_DELAY(trk, fence_timeout, tv.tv_sec);
        trk->event_active = true;
    }

    /* If all local contributions have been received, let the local host's
     * server know that we are at the "fence" point - they will callback
     * once the barrier across all participants has been completed.
     *
     * A tracker already handed to the host is excluded, and that guard is
     * load-bearing rather than defensive. pmix_server_get_tracker matches
     * on the participant set, so a contribution that arrives while the
     * host still owns the tracker is given that same tracker - a rank
     * that already contributed calling again after it reconnected, or a
     * second PMIx_Fence_nb over the same set issued before the first
     * resolved.
     * pmix_server_trk_complete then answers "yes" again (the repeat call
     * is not counted, but the count it compares already sufficed), and without
     * this test the host was handed the *same tracker pointer* a second
     * time. It then had two operations outstanding against one cbdata and
     * completed both: the first completion replies to every participant,
     * unlinks the tracker and releases it, and the second runs
     * pmix_server_modex_cbfunc on freed memory.
     *
     * The late caddy needs nothing more than to be on local_cbs, which it
     * now is - the pending completion answers it with everyone else.
     * completion_fired covers the rest of the window: get_tracker already
     * refuses a tracker whose completion has been driven, which is the
     * state the local-only and error arms below leave behind. */
    if (!trk->host_called && pmix_server_trk_complete(trk)) {
        pmix_output_verbose(2, pmix_server_globals.fence_output,
                            "fence LOCALLY complete");
        /* if a timeout was set, then we delete it here as we can
         * ONLY check for local completion. Otherwise, passing
         * the tracker object up to the host can result in
         * competing timeout events, and the host could return
         * the tracker AFTER we released it due to our internal
         * timeout firing */
        if (trk->event_active) {
            pmix_event_del(&trk->ev);
            trk->event_active = false;
        }
        /* if this is a purely local fence (i.e., all participants are local),
         * then it is done and we notify accordingly */
        if (pmix_server_globals.fence_localonly_opt && trk->local) {
            /* the modexcbfunc thread-shifts the call prior to processing,
             * so it is okay to call it directly from here. The switchyard
             * will acknowledge successful acceptance of the fence request,
             * but the client still requires a return from the callback in
             * that scenario, so we leave this caddy on the list of local cbs */
            rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
            trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
            rc = PMIX_SUCCESS;  // ensure the switchyard doesn't release the caddy
            goto cleanup;
        }
        /* this fence involves non-local procs - check if the
         * host supports it */
        if (NULL == pmix_host_server.fence_nb) {
            rc = PMIX_ERR_NOT_SUPPORTED;
            /* clear the caddy from this tracker so it can be
             * released upon return - the switchyard will send an
             * error to this caller, and so the fence completion
             * function doesn't need to do so */
            pmix_list_remove_item(&trk->local_cbs, &cd->super);
            cd->trk = NULL;
            /* we need to ensure that all other local participants don't
             * just hang waiting for the error return, so execute
             * the fence completion function - it threadshifts the call
             * prior to processing, so it is okay to call it directly
             * from here */
            trk->host_called = false; // the host will not be calling us back
            trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
            goto cleanup;
        }
        /* if the user asked us to collect data, then we have
         * to provide any locally collected data to the host
         * server so they can circulate it - only take data
         * from the specified procs as not everyone is necessarily
         * participating! And only take data intended for remote
         * or global distribution */

        PMIX_CONSTRUCT(&bucket, pmix_buffer_t);
        if (PMIX_SUCCESS != (rc = pmix_server_collect_data(trk, &bucket))) {
            PMIX_ERROR_LOG(rc);
            PMIX_DESTRUCT(&bucket);
            /* clear the caddy from this tracker so it can be
             * released upon return - the switchyard will send an
             * error to this caller, and so the fence completion
             * function doesn't need to do so */
            pmix_list_remove_item(&trk->local_cbs, &cd->super);
            cd->trk = NULL;
            /* we need to ensure that all other local participants don't
             * just hang waiting for the error return, so execute
             * the fence completion function - it threadshifts the call
             * prior to processing, so it is okay to call it directly
             * from here */
            trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
            goto cleanup;
        }
        /* now unload the blob and pass it upstairs */
        PMIX_UNLOAD_BUFFER(&bucket, data, sz);
        PMIX_DESTRUCT(&bucket);
        trk->host_called = true;
        if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
            /* the host is told less, not nothing - see
             * pmix_server_set_participants() */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        }
        rc = pmix_host_server.fence_nb(trk->pcs, trk->npcs, trk->info, trk->ninfo, data, sz,
                                       trk->modexcbfunc, trk);
        if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
            /* clear the caddy from this tracker so it can be
             * released upon return - the switchyard will send an
             * error to this caller, and so the fence completion
             * function doesn't need to do so */
            pmix_list_remove_item(&trk->local_cbs, &cd->super);
            cd->trk = NULL;
            /* we need to ensure that all other local participants don't
             * just hang waiting for the error return, so execute
             * the fence completion function - it threadshifts the call
             * prior to processing, so it is okay to call it directly
             * from here */
            trk->host_called = false; // the host will not be calling us back
            trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
        } else if (PMIX_OPERATION_SUCCEEDED == rc) {
            /* the operation was atomically completed and the host will
             * not be calling us back - ensure we notify all participants.
             * the modexcbfunc thread-shifts the call prior to processing,
             * so it is okay to call it directly from here */
            trk->host_called = false; // the host will not be calling us back
            rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
            trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
            /* ensure that the switchyard doesn't release the caddy */
            rc = PMIX_SUCCESS;
        }
    }

cleanup:
    PMIX_PROC_FREE(procs, nprocs);
    return rc;
}

/* The single predicate for deciding whether a collective's local phase
 * is complete. The tracker definition must be complete (all participating
 * nspaces registered, so nlocal is final) AND every expected local
 * participant must be accounted for - either by having contributed (an
 * entry on local_cbs) or by having departed before contributing (an entry
 * on departed). A live participant that has not yet been heard from is on
 * neither list, so the sum stays below nlocal until it either contributes
 * or departs. A rank that calls more than once is counted once - see
 * pmix_server_trk_join. See docs/how-things-work/collectives. */
bool pmix_server_trk_complete(pmix_server_trkr_t *trk)
{
    if (!trk->def_complete) {
        return false;
    }
    return pmix_server_trk_accounted(trk) >= trk->nlocal;
}

/*
 * The local participants, for the host.
 *
 * A collective reaches the host as one call per server, carrying the procs
 * the callers named - not the callers, who are this server's to know. A host
 * that can only count the calls it receives cannot say, when an operation
 * fails to complete, which procs it is still waiting for, nor check that the
 * procs that took part are the ones the operation names. So each upcall
 * carries PMIX_LOCAL_PARTICIPANTS: the procs whose calls are on the
 * tracker's local_cbs - contributors, whatever has happened to their
 * connection since; one lost before contributing is reported through the
 * departed list instead - sorted, and one entry per proc however many calls
 * it made.
 *
 * When every local proc of a namespace took part, that namespace is given
 * once, as PMIX_RANK_LOCAL_PEERS, rather than rank by rank: a whole-job
 * collective then costs the host one entry per job per node however many
 * ranks a node holds. "Local" means this server's node, so a host that
 * carries the list elsewhere carries the node with it.
 *
 * Anything a caller put under the key in its own directives is replaced:
 * the list is the server's to give.
 */
static pmix_namespace_t *find_nspace(const char *nspace)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && PMIX_CHECK_NSPACE(ns->nspace, nspace)) {
            return ns;
        }
    }
    return NULL;
}

pmix_status_t pmix_server_set_participants(pmix_info_t **info, size_t *ninfo,
                                           pmix_list_t *const cbs[], size_t ncbs)
{
    pmix_server_caddy_t *cd;
    pmix_proc_t *procs = NULL, *out = NULL;
    size_t n = 0, nall = 0, nout = 0, i, k, m;
    pmix_namespace_t *ns;
    pmix_data_array_t darray;
    pmix_info_t *iptr;
    pmix_status_t rc;
    size_t at;

    if (NULL == info || NULL == ninfo) {
        return PMIX_ERR_BAD_PARAM;
    }
    for (i = 0; i < ncbs; i++) {
        if (NULL != cbs[i]) {
            nall += pmix_list_get_size(cbs[i]);
        }
    }
    if (0 < nall) {
        PMIX_PROC_CREATE(procs, nall);
        PMIX_PROC_CREATE(out, nall);
        if (NULL == procs || NULL == out) {
            rc = PMIX_ERR_NOMEM;
            goto done;
        }
        for (i = 0; i < ncbs; i++) {
            if (NULL == cbs[i]) {
                continue;
            }
            PMIX_LIST_FOREACH (cd, cbs[i], pmix_server_caddy_t) {
                if (NULL == cd->peer || NULL == cd->peer->info ||
                    NULL == cd->peer->info->pname.nspace) {
                    continue;
                }
                PMIX_LOAD_PROCID(&procs[n], cd->peer->info->pname.nspace,
                                 cd->peer->info->pname.rank);
                ++n;
            }
        }
        qsort(procs, n, sizeof(pmix_proc_t), pmix_util_compare_proc);
        /* one entry per proc, then one per namespace whose every local
         * proc is here */
        for (i = 0, k = 0; i < n; i++) {
            if (0 == k || !PMIX_CHECK_PROCID(&procs[k - 1], &procs[i])) {
                if (k != i) {
                    memcpy(&procs[k], &procs[i], sizeof(pmix_proc_t));
                }
                ++k;
            }
        }
        n = k;
        for (i = 0; i < n; i = k) {
            for (k = i; k < n && PMIX_CHECK_NSPACE(procs[k].nspace, procs[i].nspace); k++) {
            }
            ns = find_nspace(procs[i].nspace);
            if (NULL != ns && 0 < ns->nlocalprocs && (k - i) == ns->nlocalprocs) {
                PMIX_LOAD_PROCID(&out[nout], procs[i].nspace, PMIX_RANK_LOCAL_PEERS);
                ++nout;
            } else {
                memcpy(&out[nout], &procs[i], (k - i) * sizeof(pmix_proc_t));
                nout += k - i;
            }
        }
    }
    darray.type = PMIX_PROC;
    darray.array = (0 < nout) ? out : NULL;
    darray.size = nout;

    /* already there - a caller's, or ours from an earlier upcall */
    for (m = 0; NULL != *info && m < *ninfo; m++) {
        if (PMIX_CHECK_KEY(&(*info)[m], PMIX_LOCAL_PARTICIPANTS)) {
            PMIX_VALUE_DESTRUCT(&(*info)[m].value);
            rc = PMIx_Value_load(&(*info)[m].value, &darray, PMIX_DATA_ARRAY);
            goto done;
        }
    }
    PMIX_INFO_CREATE(iptr, *ninfo + 1);
    if (NULL == iptr) {
        rc = PMIX_ERR_NOMEM;
        goto done;
    }
    /* ahead of the slots the handlers seed at the end - the sorted-array
     * flag and the status - so they keep the places they were given */
    for (at = *ninfo; 0 < at; at--) {
        if (!PMIX_CHECK_KEY(&(*info)[at - 1], PMIX_LOCAL_COLLECTIVE_STATUS) &&
            !PMIX_CHECK_KEY(&(*info)[at - 1], PMIX_SORTED_PROC_ARRAY)) {
            break;
        }
    }
    for (m = 0, k = 0; m <= *ninfo; m++) {
        if (m == at) {
            PMIX_INFO_LOAD(&iptr[k], PMIX_LOCAL_PARTICIPANTS, &darray, PMIX_DATA_ARRAY);
            ++k;
        }
        if (m < *ninfo) {
            PMIX_INFO_XFER(&iptr[k], &(*info)[m]);
            ++k;
        }
    }
    if (NULL != *info) {
        PMIX_INFO_FREE(*info, *ninfo);
    }
    *info = iptr;
    *ninfo += 1;
    rc = PMIX_SUCCESS;

done:
    if (NULL != procs) {
        PMIX_PROC_FREE(procs, nall);
    }
    if (NULL != out) {
        PMIX_PROC_FREE(out, nall);
    }
    return rc;
}

/*
 * Expiry: handing a collective up before all of its local participants
 * have called.
 *
 * A collective is collected locally and handed to the host once every local
 * participant has called. When it runs out of time first - its own
 * PMIX_TIMEOUT fires, or the host says so (PMIx_server_collective_expire) -
 * it used to be failed here, and the host never heard: a host waiting on
 * every server could say only that some had not reported, not which of
 * their processes had not called. Now, when there is a host to hand it to,
 * it goes up as it stands: PMIX_ERR_TIMEOUT as its local status, and the
 * participants it has. The host completes it like any other, with the
 * status it decides on. Each server's timer starts when its own first
 * participant calls, so the servers' deadlines differ; a host that wants
 * one deadline for all of them expires each server's collective itself.
 *
 * A process that calls the collective after it has gone up is answered
 * PMIX_ERR_TIMEOUT rather than added: the host has the participant list
 * already, and that process missed the deadline.
 */
pmix_status_t pmix_server_trk_expire(pmix_server_trkr_t *trk)
{
    pmix_trkr_caddy_t *tcd;
    bool have_host;

    if (trk->host_called || trk->completion_fired || trk->expired) {
        return PMIX_ERR_NOT_FOUND;
    }
    if (trk->local) {
        /* the host plays no part in a strictly local collective */
        return PMIX_ERR_NOT_SUPPORTED;
    }
    switch (trk->type) {
    case PMIX_FENCENB_CMD:
        have_host = (NULL != pmix_host_server.fence_nb);
        break;
    case PMIX_CONNECTNB_CMD:
        have_host = (NULL != pmix_host_server.connect);
        break;
    case PMIX_DISCONNECTNB_CMD:
        have_host = (NULL != pmix_host_server.disconnect);
        break;
    default:
        have_host = false;
        break;
    }
    if (!have_host) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    tcd = PMIX_NEW(pmix_trkr_caddy_t);
    if (NULL == tcd) {
        return PMIX_ERR_NOMEM;
    }
    trk->expired = true;
    pmix_server_set_collective_status(trk->info, trk->ninfo, PMIX_ERR_TIMEOUT);
    /* the caddy's destructor gives this reference back */
    PMIX_RETAIN(trk);
    tcd->trk = trk;
    /* we are on the progress thread, as the handler expects */
    pmix_server_execute_collective(0, 0, tcd);
    return PMIX_SUCCESS;
}

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_collective_op_t op;
    const char *id;
    const pmix_proc_t *procs;
    size_t nprocs;
    pmix_op_cbfunc_t cbfunc;
    void *cbdata;
} pmix_expire_caddy_t;
static PMIX_CLASS_INSTANCE(pmix_expire_caddy_t, pmix_object_t, NULL, NULL);

static void _expire(int sd, short args, void *cbdata)
{
    pmix_expire_caddy_t *cd = (pmix_expire_caddy_t *) cbdata;
    pmix_server_trkr_t *trk = NULL;
    pmix_cmd_t type;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);
    switch (cd->op) {
    case PMIX_COLLECTIVE_GROUP_CONSTRUCT:
        rc = pmix_server_grp_expire(PMIX_GROUP_CONSTRUCT, cd->id);
        break;
    case PMIX_COLLECTIVE_GROUP_DESTRUCT:
        rc = pmix_server_grp_expire(PMIX_GROUP_DESTRUCT, cd->id);
        break;
    case PMIX_COLLECTIVE_FENCE:
    case PMIX_COLLECTIVE_CONNECT:
    case PMIX_COLLECTIVE_DISCONNECT:
        type = (PMIX_COLLECTIVE_FENCE == cd->op)     ? PMIX_FENCENB_CMD
               : (PMIX_COLLECTIVE_CONNECT == cd->op) ? PMIX_CONNECTNB_CMD
                                                     : PMIX_DISCONNECTNB_CMD;
        rc = PMIX_ERR_NOT_FOUND;
        if (NULL != cd->procs && 0 < cd->nprocs) {
            /* the lookup compares - it changes nothing when given no id */
            trk = pmix_server_get_tracker(NULL, (pmix_proc_t *) cd->procs, cd->nprocs, type);
        }
        if (NULL != trk && trk->type == type) {
            rc = pmix_server_trk_expire(trk);
        }
        break;
    default:
        rc = PMIX_ERR_BAD_PARAM;
        break;
    }
    if (PMIX_ERR_NOT_SUPPORTED == rc) {
        /* nothing the host can be handed - a collective it plays no
         * part in is not one it can expire */
        rc = PMIX_ERR_NOT_FOUND;
    }
    if (NULL != cd->cbfunc) {
        cd->cbfunc(rc, cd->cbdata);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t PMIx_server_collective_expire(pmix_collective_op_t op, const char *id,
                                            const pmix_proc_t procs[], size_t nprocs,
                                            const pmix_info_t info[], size_t ninfo,
                                            pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_expire_caddy_t *cd;
    pmix_lock_t mylock;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo);

    pmix_output_verbose(2, pmix_server_globals.base_output, "pmix:server collective expire");

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }
    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }
    if (PMIX_COLLECTIVE_GROUP_CONSTRUCT == op || PMIX_COLLECTIVE_GROUP_DESTRUCT == op) {
        if (NULL == id) {
            return PMIX_ERR_BAD_PARAM;
        }
    } else if (PMIX_COLLECTIVE_FENCE == op || PMIX_COLLECTIVE_CONNECT == op ||
               PMIX_COLLECTIVE_DISCONNECT == op) {
        if (NULL == procs || 0 == nprocs) {
            return PMIX_ERR_BAD_PARAM;
        }
    } else {
        return PMIX_ERR_BAD_PARAM;
    }

    cd = PMIX_NEW(pmix_expire_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->op = op;
    cd->id = id;
    cd->procs = procs;
    cd->nprocs = nprocs;
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;

    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_collective_expire")) {
            /* waiting for the event we would post, on the thread that
             * would run it */
            PMIX_RELEASE(cd);
            return PMIX_ERR_WOULD_BLOCK;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->cbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _expire);
        PMIX_WAIT_THREAD(&mylock);
        rc = mylock.status;
        if (PMIX_SUCCESS == rc) {
            rc = PMIX_OPERATION_SUCCEEDED;
        }
        PMIX_DESTRUCT_LOCK(&mylock);
        return rc;
    }
    PMIX_THREADSHIFT(cd, _expire);
    return PMIX_SUCCESS;
}

pmix_status_t pmix_server_trk_set_participants(pmix_server_trkr_t *trk)
{
    pmix_list_t *cbs[1];

    cbs[0] = &trk->local_cbs;
    return pmix_server_set_participants(&trk->info, &trk->ninfo, cbs, 1);
}

/* How many of the expected local participants are accounted for: one per
 * process that contributed, however many connections it contributed
 * through (nduplicate - see pmix_server_trk_join), and one per participant
 * that departed before it could. */
size_t pmix_server_trk_accounted(pmix_server_trkr_t *trk)
{
    return pmix_list_get_size(&trk->local_cbs) - trk->nduplicate +
           pmix_list_get_size(&trk->departed);
}

/* Record a collective's completion status in the tracker's info array. The
 * participant handlers seed a PMIX_LOCAL_COLLECTIVE_STATUS slot; locate it by
 * key rather than by position. It is the last element for the fence and
 * disconnect families, but connect appends per-participant endpoint info and
 * (for cross-namespace connects) job-level info AFTER that slot (see
 * pmix_server_connect), so a positional write to info[ninfo-1] would clobber
 * the appended info and leave the real status slot stale. Locating by key is
 * correct for every family and cannot underflow when info is unset. The key
 * alone would find an entry a participant sent under it as well, so those are
 * removed as they arrive (pmix_server_is_collective_key), and only a value of
 * the type we seed is taken for the slot. If the
 * slot is absent this is a no-op. Shared with the collective-status unit test
 * (test/unit/collective_status.c). */
void pmix_server_set_collective_status(pmix_info_t *info, size_t ninfo,
                                       pmix_status_t status)
{
    size_t n;

    if (NULL == info) {
        return;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_LOCAL_COLLECTIVE_STATUS) &&
            PMIX_STATUS == info[n].value.type) {
            info[n].value.data.status = status;
            return;
        }
    }
}

/* The reader half of the above. Locate the slot by key for the same
 * reason the setter does: connect appends per-participant endpoint and
 * job-level info past it, so the positional read the fence handler uses
 * on its own arms is only correct for the families that append nothing.
 * A tracker carrying no status slot has not been degraded by anything,
 * so report success. */
pmix_status_t pmix_server_get_collective_status(pmix_info_t *info, size_t ninfo)
{
    size_t n;

    if (NULL == info) {
        return PMIX_SUCCESS;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_LOCAL_COLLECTIVE_STATUS) &&
            PMIX_STATUS == info[n].value.type) {
            return info[n].value.data.status;
        }
    }
    return PMIX_SUCCESS;
}

/* Account for a lost peer across every in-flight fence/connect/disconnect
 * collective. This is the fence family's counterpart to the group family's
 * pmix_server_grp_peer_lost(), and both are called from the one place that
 * learns a client's socket has dropped - lost_connection() in the PTL base,
 * through pmix_server_rank_lost(). It lives here, beside the tracker engine
 * it walks, so the two families' loss accounting sits next to the state it
 * touches and can be exercised directly by a unit test
 * (test/unit/trk_peer_lost.c).
 *
 * "Lost" means abnormal termination. A peer that dropped its connection by
 * calling PMIx_Finalize has NOT left the accounting: nptr->nlocalprocs is
 * deliberately left alone for it and the peer object is tombstoned rather
 * than retired, so the rank remains an expected participant and is free to
 * PMIx_Init again and contribute - which is exactly what a client cycling
 * init/finalize (MPI Sessions) does. Recording such a rank as departed
 * would count it twice and let a collective complete without it. See
 * docs/how-things-work/collectives and issue #4113. */
void pmix_server_trk_peer_lost(pmix_peer_t *peer)
{
    pmix_proc_t proc;

    if (peer->finalized) {
        /* an orderly departure - not a loss */
        return;
    }
    PMIX_LOAD_PROCID(&proc, peer->info->pname.nspace, peer->info->pname.rank);
    pmix_server_trk_proc_lost(&proc);
}

/* The same accounting for a process known only by name. The host can tell us
 * a process is gone before we see its socket drop - it deregisters the client
 * when it reaps it - and then there may be no peer left to ask, or never was
 * one: a process that died before it connected. The caller has decided this
 * is a loss; nothing here asks again.
 *
 * The tracker may be released here (a loss can complete the collective), so
 * the walk uses FOREACH_SAFE. */
void pmix_server_trk_proc_lost(const pmix_proc_t *proc)
{
    pmix_server_trkr_t *trk, *tnxt;
    pmix_server_caddy_t *rinfo;
    pmix_proclist_t *dp;
    pmix_status_t rc;
    pmix_buffer_t bucket;
    char *data;
    size_t sz;
    bool flag;
    size_t n;

    PMIX_LIST_FOREACH_SAFE (trk, tnxt, &pmix_server_globals.collectives, pmix_server_trkr_t) {
        /* check if this process should be participating in this collective */
        flag = false;
        for (n = 0; n < trk->npcs; n++) {
            if (PMIX_CHECK_NAMES(&trk->pcs[n], proc)) {
                flag = true;
                break;
            }
        }
        if (!flag) {
            continue;
        }
        /* Determine whether this participant has already contributed.
         * Its rank counts as contributed if any of its local peers -
         * its connection now, or one it had before reconnecting - has
         * an entry on local_cbs. If so, the contribution and the
         * data it already delivered stand: we ignore the loss for
         * this collective. We do NOT reduce the expected count and do
         * NOT remove the contribution, so the collective neither
         * completes early nor drops the departed peer's data. The
         * dead peer's reply caddy is harmless - its socket has been
         * closed, so the eventual QUEUE_REPLY is dropped rather than
         * sent. */
        flag = false;
        PMIX_LIST_FOREACH (rinfo, &trk->local_cbs, pmix_server_caddy_t) {
            if (PMIX_CHECK_NAMES(&rinfo->peer->info->pname, proc)) {
                flag = true;
                break;
            }
        }
        if (flag) {
            /* already contributed - nothing to account for */
            continue;
        }
        /* lost before this collective was counted, back since, and lost
         * again before contributing: nlocal never counted it, so neither
         * may its departure - see pmix_server_trk_join */
        flag = false;
        PMIX_LIST_FOREACH (dp, &trk->excluded, pmix_proclist_t) {
            if (PMIX_CHECK_NAMES(&dp->proc, proc)) {
                flag = true;
                break;
            }
        }
        if (flag) {
            continue;
        }
        /* This participant had not yet contributed and now never will.
         * Record its rank as departed (once) so the collective can
         * complete on the remaining live participants instead of
         * hanging forever. Participation is tracked per rank, matching
         * the way nlocal is counted, so a rank lost twice does not add
         * a second departed entry. */
        flag = false;
        PMIX_LIST_FOREACH (dp, &trk->departed, pmix_proclist_t) {
            if (PMIX_CHECK_NAMES(&dp->proc, proc)) {
                flag = true;
                break;
            }
        }
        if (!flag) {
            dp = PMIX_NEW(pmix_proclist_t);
            if (NULL == dp) {
                /* we cannot record the departure, so leave this
                 * collective's accounting alone rather than reporting a
                 * health it has not been given - its PMIX_TIMEOUT, if
                 * one was set, is what will release the survivors */
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                continue;
            }
            PMIX_LOAD_PROCID(&dp->proc, proc->nspace, proc->rank);
            pmix_list_append(&trk->departed, &dp->super);
        }
        /* report the collective's health to the surviving participants:
         * partial success if any expected participant is still awaited,
         * else lost-connection */
        if (pmix_server_trk_accounted(trk) < trk->nlocal) {
            rc = PMIX_ERR_PARTIAL_SUCCESS;
        } else {
            rc = PMIX_ERR_LOST_CONNECTION;
        }
        /* record the collective's health in the status slot the
         * participant handlers seeded (located by key, since connect
         * appends info after it - see pmix_server_set_collective_status) */
        pmix_server_set_collective_status(trk->info, trk->ninfo, rc);
        /* if the host has already been called for this tracker,
         * then the local phase is frozen - just wait for the host
         * to return from the operation */
        if (trk->host_called) {
            continue;
        }
        /* likewise if this tracker's completion has already been driven.
         * It is still on the collectives list and still answers
         * pmix_server_trk_complete() - its completion handler is
         * thread-shifted and has not run yet - but it is spoken for, and
         * completing it again would hand two handlers the same tracker to
         * unlink and release. This is the common case, not an exotic one:
         * a strictly local collective never sets host_called, so a
         * participant dropping its connection in the window between a
         * local fence completing and its handler running lands here. */
        if (trk->completion_fired) {
            continue;
        }
        /* are we now locally complete? */
        if (pmix_server_trk_complete(trk)) {
            /* The loss of this participant is about to complete the
             * collective, so an armed PMIX_TIMEOUT timer has to come
             * down first - this is the same rule pmix_server_fence
             * applies at its own completion point, and this sweep is
             * where a timer is most likely to be armed, since a
             * timeout is exactly what a participant dropping its
             * connection would otherwise produce. Every arm below
             * either hands the tracker to the host or drives a
             * completion function, and both end with the tracker
             * unlinked and released: a timer left armed then fires
             * fence_timeout/connect_timeout on freed memory, or
             * races the host's completion for the right to release
             * it a second time. */
            if (trk->event_active) {
                pmix_event_del(&trk->ev);
                trk->event_active = false;
            }
            /* if this is a local-only collective, then resolve it now */
            if (trk->local) {
                /* everyone else has called in - we need to let them know
                 * that this proc has disappeared
                 * as otherwise the collective will never complete */
                if (PMIX_FENCENB_CMD == trk->type) {
                    if (NULL != trk->modexcbfunc) {
                        trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
                    }
                } else if (PMIX_CONNECTNB_CMD == trk->type) {
                    if (NULL != trk->op_cbfunc) {
                        trk->op_cbfunc(rc, trk);
                    }
                } else if (PMIX_DISCONNECTNB_CMD == trk->type) {
                    if (NULL != trk->op_cbfunc) {
                        trk->op_cbfunc(rc, trk);
                    }
                }
                /* there is deliberately no group arm: a group collective
                 * is a grp_block_t on pmix_server_globals.grp_collectives,
                 * never a tracker on this list, and its loss accounting is
                 * pmix_server_grp_peer_lost() */
            } else {
                /* The host has not been called, so we have to pass the
                 * call up or the global collective will hang. This is the
                 * same hand-off pmix_server_execute_collective performs,
                 * and it has to be spelled the same way here - the three
                 * things below were each missing, and each of them ended
                 * with the surviving local participants stuck in the
                 * collective they had already called:
                 *
                 *  - the host entry point has to be screened, because
                 *    nothing on this path has checked it (the arms in
                 *    pmix_server_fence check it only on the arm where the
                 *    collective completed while that function still held
                 *    the tracker, which is by definition not this one);
                 *  - PMIX_OPERATION_SUCCEEDED is a success, and says the
                 *    host will not call back - so we owe the replies. Read
                 *    as a failure it released the tracker instead, and the
                 *    caddy destructor sends nothing;
                 *  - a genuine failure return owes those same replies,
                 *    rather than an unlink-and-release that frees every
                 *    participant's caddy unanswered. */
                if (PMIX_FENCENB_CMD == trk->type) {
                    if (NULL == pmix_host_server.fence_nb) {
                        pmix_server_fail_collective(trk, PMIX_ERR_NOT_SUPPORTED);
                        continue;
                    }
                    /* This is the tracker's one and only up-call, so it
                     * carries the contribution of every local participant
                     * that did call in. Handing the host NULL here meant a
                     * PMIX_COLLECT_DATA fence lost this node's data
                     * outright whenever a participant died before
                     * contributing: the survivors' committed values were
                     * never circulated, and the remote ranks - which have
                     * no idea a peer was lost here - saw a fence complete
                     * with those keys simply absent. */
                    PMIX_CONSTRUCT(&bucket, pmix_buffer_t);
                    rc = pmix_server_collect_data(trk, &bucket);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DESTRUCT(&bucket);
                        pmix_server_fail_collective(trk, rc);
                        continue;
                    }
                    PMIX_UNLOAD_BUFFER(&bucket, data, sz);
                    PMIX_DESTRUCT(&bucket);
                    /* the blob transfers to the host on the call - see
                     * pmix_server_fence */
                    trk->host_called = true;
                    if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
                        /* the host is told less, not nothing - see
                         * pmix_server_set_participants() */
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    }
                    rc = pmix_host_server.fence_nb(trk->pcs, trk->npcs, trk->info,
                                                   trk->ninfo, data, sz,
                                                   trk->modexcbfunc, trk);
                    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                        pmix_server_fail_collective(trk, rc);
                    } else if (PMIX_OPERATION_SUCCEEDED == rc) {
                        trk->host_called = false;
                        rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
                        trk->modexcbfunc(rc, NULL, 0, trk, NULL, NULL);
                    }
                } else if (PMIX_CONNECTNB_CMD == trk->type) {
                    if (NULL == pmix_host_server.connect) {
                        pmix_server_fail_collective(trk, PMIX_ERR_NOT_SUPPORTED);
                        continue;
                    }
                    trk->host_called = true;
                    if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
                        /* the host is told less, not nothing - see
                         * pmix_server_set_participants() */
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    }
                    rc = pmix_host_server.connect(trk->pcs, trk->npcs, trk->info,
                                                  trk->ninfo, trk->op_cbfunc, trk);
                    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                        pmix_server_fail_collective(trk, rc);
                    } else if (PMIX_OPERATION_SUCCEEDED == rc) {
                        trk->host_called = false;
                        rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
                        trk->op_cbfunc(rc, trk);
                    }
                } else if (PMIX_DISCONNECTNB_CMD == trk->type) {
                    if (NULL == pmix_host_server.disconnect) {
                        pmix_server_fail_collective(trk, PMIX_ERR_NOT_SUPPORTED);
                        continue;
                    }
                    trk->host_called = true;
                    if (PMIX_SUCCESS != pmix_server_trk_set_participants(trk)) {
                        /* the host is told less, not nothing - see
                         * pmix_server_set_participants() */
                        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    }
                    rc = pmix_host_server.disconnect(trk->pcs, trk->npcs, trk->info,
                                                     trk->ninfo, trk->op_cbfunc, trk);
                    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
                        pmix_server_fail_collective(trk, rc);
                    } else if (PMIX_OPERATION_SUCCEEDED == rc) {
                        trk->host_called = false;
                        rc = pmix_server_get_collective_status(trk->info, trk->ninfo);
                        trk->op_cbfunc(rc, trk);
                    }
                }
            }
        }
    }
}
