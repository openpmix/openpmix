/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2024 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "gds_shmem3_store.h"
#include "gds_shmem3_utils.h"

#include "src/util/pmix_hash.h"

#include "src/mca/bfrops/base/bfrop_base_tma.h"

/**
 * Convenience function for creating an initialized pmix_kval_t.
 */
static pmix_kval_t *
newkval(
    const char *key,
    pmix_tma_t *tma
) {
    pmix_kval_t *kv = PMIX_NEW(pmix_kval_t, tma);
    if (PMIX_LIKELY(kv)) {
        kv->key = pmix_tma_strdup(tma, key);
        if (PMIX_UNLIKELY(!kv->key)) {
            PMIX_RELEASE(kv);
            return kv;
        }
        kv->value = pmix_tma_calloc(tma, 1, sizeof(pmix_value_t));
        if (PMIX_UNLIKELY(!kv->value)) {
            PMIX_RELEASE(kv);
            return kv;
        }
    }
    return kv;
}

/**
 * Populates the provided with the elements present in the given comma-delimited
 * string. If the list is not empty, it is first cleared and then set.
 */
static inline pmix_status_t
set_host_aliases_from_cds(
    pmix_list_t *list,
    const char *cds
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_tma_t *const tma = pmix_obj_get_tma(&list->super);

    // If the list isn't empty, release remove and release its items.
    if (!pmix_list_is_empty(list)) {
        pmix_list_item_t *it;
        while (NULL != (it = pmix_list_remove_first(list))) {
            PMIX_RELEASE(it);
        }
    }

    // Now, add each element present in the comma-delimited string list. Not
    // using our TMA because this is a temporary value.
    char **tmp = PMIx_Argv_split(cds, ',');
    if (PMIX_UNLIKELY(!tmp)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        goto out;
    }

    for (size_t i = 0; NULL != tmp[i]; i++) {
        pmix_gds_shmem3_host_alias_t *alias;
        alias = PMIX_NEW(pmix_gds_shmem3_host_alias_t, tma);
        if (PMIX_UNLIKELY(!alias)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }

        alias->name = pmix_tma_strdup(tma, tmp[i]);
        if (PMIX_UNLIKELY(!alias->name)) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            break;
        }
        pmix_list_append(list, &alias->super);
    }
out:
    PMIx_Argv_free(tmp);
    return rc;
}

static pmix_status_t
cache_node_info(
    pmix_info_t *info,
    size_t ninfo,
    pmix_list_t *cache,
    pmix_gds_shmem3_nodeinfo_t **nodeinfo
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_tma_t *const tma = pmix_obj_get_tma(&cache->super);
    bool have_node_id_info = false;

    pmix_gds_shmem3_nodeinfo_t *iinfo = PMIX_NEW(pmix_gds_shmem3_nodeinfo_t, tma);
    if (PMIX_UNLIKELY(!iinfo)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    // Cache the values while searching for the nodeid and/or hostname.
    for (size_t j = 0; j < ninfo; j++) {
        PMIX_GDS_SHMEM3_VVOUT(
            "%s:%s for key=%s", __func__,
            PMIX_NAME_PRINT(&pmix_globals.myid), info[j].key
        );
        if (PMIX_CHECK_KEY(&info[j], PMIX_NODEID)) {
            have_node_id_info = true;
            rc = PMIx_Value_get_number(&info[j].value, &iinfo->nodeid, PMIX_UINT32);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                goto out;
            }
        }
        else if (PMIX_CHECK_KEY(&info[j], PMIX_HOSTNAME)) {
            // The array comes from a host or off the wire, so do not
            // assume the value is the type the key calls for.
            if (PMIX_STRING != info[j].value.type ||
                NULL == info[j].value.data.string) {
                rc = PMIX_ERR_TYPE_MISMATCH;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            have_node_id_info = true;
            iinfo->hostname = pmix_tma_strdup(
                tma, info[j].value.data.string
            );
            if (PMIX_UNLIKELY(!iinfo->hostname)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
        }
        else if (PMIX_CHECK_KEY(&info[j], PMIX_HOSTNAME_ALIASES)) {
            if (PMIX_STRING != info[j].value.type ||
                NULL == info[j].value.data.string) {
                rc = PMIX_ERR_TYPE_MISMATCH;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            have_node_id_info = true;
            // info[j].value.data.string is a
            // comma-delimited string of hostnames.
            rc = set_host_aliases_from_cds(
                iinfo->aliases,
                info[j].value.data.string
            );
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            // Need to cache this value as well.
            /* a value whose payload lives outside it cannot be shared -
             * see pmix_gds_shmem3_segment_can_hold() */
            if (pmix_gds_shmem3_hold_back(&info[j].value)) {
                continue;
            }
            pmix_kval_t *kv = newkval(info[j].key, tma);
            if (PMIX_UNLIKELY(!kv)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            rc = pmix_bfrops_base_tma_value_xfer(kv->value, &info[j].value, tma);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kv);
                goto out;
            }
            pmix_list_append(cache, &kv->super);
        }
        else {
            /* a value whose payload lives outside it cannot be shared -
             * see pmix_gds_shmem3_segment_can_hold() */
            if (pmix_gds_shmem3_hold_back(&info[j].value)) {
                continue;
            }
            pmix_kval_t *kv = newkval(info[j].key, tma);
            if (PMIX_UNLIKELY(!kv)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            rc = pmix_bfrops_base_tma_value_xfer(kv->value, &info[j].value, tma);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kv);
                break;
            }
            pmix_list_append(cache, &kv->super);
        }
    }
    // Make sure that the caller passed us node identifier info.
    if (PMIX_UNLIKELY(!have_node_id_info)) {
        rc = PMIX_ERR_BAD_PARAM;
    }
out:
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(iinfo);
    }
    *nodeinfo = iinfo;
    return rc;
}

static pmix_status_t
store_node_array(
    pmix_value_t *val,
    pmix_list_t *target
) {
    pmix_status_t rc = PMIX_SUCCESS;

    // We expect an array of node-level info for a specific
    // node. Make sure we were given the correct type.
    pmix_info_t *info;
    size_t ninfo;
    if (PMIX_UNLIKELY(!pmix_gds_base_info_array(val, &info, &ninfo))) {
        rc = PMIX_ERR_TYPE_MISMATCH;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    // Construct node info cache from provided data.
    pmix_tma_t *const tma = pmix_obj_get_tma(&target->super);
    pmix_list_t *cache = PMIX_NEW(pmix_list_t, tma);
    if (PMIX_UNLIKELY(!cache)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    pmix_gds_shmem3_nodeinfo_t *nodeinfo;
    rc = cache_node_info(info, ninfo, cache, &nodeinfo);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        goto out;
    }

    pmix_kval_t *cache_kv;
    while ((cache_kv = (pmix_kval_t *)pmix_list_remove_first(cache))) {
        pmix_list_append(nodeinfo->info, &cache_kv->super);
    }

    pmix_list_append(target, &nodeinfo->super);
out:
    PMIX_LIST_DESTRUCT(cache);
    return rc;
}

static pmix_status_t
store_app_array(
    pmix_gds_shmem3_job_t *job,
    pmix_value_t *val
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_gds_shmem3_app_t *app = NULL;

    // Apps must belong to a job.
    if (PMIX_UNLIKELY(!job)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    // We expect an array of app-level info. Make sure we were given
    // the correct type.
    pmix_info_t *info;
    size_t size;
    if (PMIX_UNLIKELY(!pmix_gds_base_info_array(val, &info, &size))) {
        PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
        return PMIX_ERR_TYPE_MISMATCH;
    }

    pmix_tma_t *const tma = pmix_gds_shmem3_get_job_tma(job);
    // Setup arrays and lists.
    pmix_list_t *app_cache = PMIX_NEW(pmix_list_t, tma);
    if (PMIX_UNLIKELY(!app_cache)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    pmix_list_t *node_cache = PMIX_NEW(pmix_list_t, tma);
    if (PMIX_UNLIKELY(!node_cache)) {
        PMIX_LIST_DESTRUCT(app_cache);
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    for (size_t j = 0; j < size; j++) {
        PMIX_GDS_SHMEM3_VVOUT(
            "%s:%s for key=%s", __func__,
            PMIX_NAME_PRINT(&pmix_globals.myid), info[j].key
        );
        if (PMIX_CHECK_KEY(&info[j], PMIX_APPNUM)) {
            uint32_t appnum;
            rc = PMIx_Value_get_number(&info[j].value, &appnum, PMIX_UINT32);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            // This is an error: there can be only
            // one app described in this array.
            if (PMIX_UNLIKELY(NULL != app)) {
                PMIX_RELEASE(app);
                rc = PMIX_ERR_BAD_PARAM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            app = PMIX_NEW(pmix_gds_shmem3_app_t, tma);
            if (PMIX_UNLIKELY(!app)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            app->appnum = appnum;
        }
        else if (PMIX_CHECK_KEY(&info[j], PMIX_NODE_INFO_ARRAY)) {
            rc = store_node_array(&info[j].value, node_cache);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                goto out;
            }
        }
        else {
            /* a value whose payload lives outside it cannot be shared -
             * see pmix_gds_shmem3_segment_can_hold() */
            if (pmix_gds_shmem3_hold_back(&info[j].value)) {
                continue;
            }
            pmix_kval_t *kv = newkval(info[j].key, tma);
            if (PMIX_UNLIKELY(!kv)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            rc = pmix_bfrops_base_tma_value_xfer(kv->value, &info[j].value, tma);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kv);
                goto out;
            }
            pmix_list_append(app_cache, &kv->super);
        }
    }

    if (NULL == app) {
        // Per the standard, they don't have to provide us with
        // an appnum so long as only one app is in the job.
        if (0 == pmix_list_get_size(job->smdata->appinfo)) {
            app = PMIX_NEW(pmix_gds_shmem3_app_t, tma);
            if (PMIX_UNLIKELY(!app)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            app->appnum = 0;
        }
        else {
            // This is not allowed to happen: they are required
            // to provide us with an app number per the standard.
            rc = PMIX_ERR_BAD_PARAM;
            PMIX_ERROR_LOG(rc);
            goto out;
        }
    }
    // Add it to our list of apps.
    pmix_list_append(job->smdata->appinfo, &app->super);
    // Point the app at its job.
    if (NULL == app->job) {
        // Do NOT retain the tracker. We will not release it in the app
        // destructor. If we retain the tracker, then we won't release it later
        // because the refcount is wrong.
        app->job = job;
    }
    // Transfer the app-level data across.
    pmix_kval_t *akv;
    while ((akv = (pmix_kval_t *)pmix_list_remove_first(app_cache))) {
        pmix_list_append(app->appinfo, &akv->super);
    }
    // Transfer the associated node-level data across.
    pmix_gds_shmem3_nodeinfo_t *nd;
    while ((nd = (pmix_gds_shmem3_nodeinfo_t *)pmix_list_remove_first(node_cache))) {
        pmix_list_append(app->nodeinfo, &nd->super);
    }
out:
    PMIX_LIST_DESTRUCT(app_cache);
    PMIX_LIST_DESTRUCT(node_cache);
    return rc;
}

static pmix_status_t
store_proc_data(
    pmix_gds_shmem3_job_t *job,
    const pmix_kval_t *kval
) {
    pmix_status_t rc = PMIX_SUCCESS;

    // First, make sure this is proc data.
    if (PMIX_UNLIKELY(!PMIX_CHECK_KEY(kval, PMIX_PROC_INFO_ARRAY))) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    // We are expecting an array of data pertaining to a specific proc.
    pmix_info_t *info;
    size_t size;
    if (PMIX_UNLIKELY(!pmix_gds_base_info_array(kval->value, &info, &size))) {
        PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
        return PMIX_ERR_TYPE_MISMATCH;
    }
    // The array has to say which proc it describes - the host may do
    // that with a rank or a procid, in any position.
    pmix_rank_t rank;
    size_t idpos;
    rc = pmix_gds_base_proc_array_id(info, size, &rank, &idpos);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    pmix_hash_table_t *const ht = job->smdata->local_hashtab;
    pmix_tma_t *const tma = pmix_obj_get_tma(&ht->super);

    // Cycle through the values for this rank and store them, skipping
    // the entry that identified the array.
    for (size_t j = 0; j < size; j++) {
        if (j == idpos) {
            continue;
        }
        if (pmix_gds_shmem3_hold_back(&info[j].value)) {
            continue;
        }
        pmix_kval_t *kv = PMIX_NEW(pmix_kval_t, tma);
        kv->key = info[j].key;
        kv->value = &info[j].value;
        PMIX_GDS_SHMEM3_VVOUT(
            "%s:%s for nspace=%s rank=%u key=%s",
            __func__, PMIX_NAME_PRINT(&pmix_globals.myid),
            job->nspace_id, rank, kv->key
        );
        // Store it in the hash_table, numbering the key against the
        // segment's own index rather than this process's global one -
        // the clients that read this table do not share our numbering.
        rc = pmix_hash_store(ht, rank, kv, NULL, 0, job->smdata->keyindex);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            return rc;
        }
    }
    return rc;
}

pmix_status_t
pmix_gds_shmem3_store_session_array(
    pmix_gds_shmem3_job_t *job,
    pmix_value_t *val
) {
    pmix_status_t rc = PMIX_SUCCESS;

    // We expect an array of session-level info.
    pmix_info_t *info;
    size_t ninfo;
    if (PMIX_UNLIKELY(!pmix_gds_base_info_array(val, &info, &ninfo))) {
        PMIX_ERROR_LOG(PMIX_ERR_TYPE_MISMATCH);
        return PMIX_ERR_TYPE_MISMATCH;
    }

    // The first value is required to be the session ID, so there has to be
    // a first value to look at.
    if (PMIX_UNLIKELY(0 == ninfo)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    if (PMIX_UNLIKELY(!PMIX_CHECK_KEY(&info[0], PMIX_SESSION_ID))) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

    uint32_t sid;
    rc = PMIx_Value_get_number(&info[0].value, &sid, PMIX_UINT32);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    pmix_gds_shmem3_session_t *sesh;
    sesh = pmix_gds_shmem3_get_session_tracker(job, sid, false);
    if (PMIX_UNLIKELY(!sesh)) {
        rc = PMIX_ERROR;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    /* A session that already has a published segment is being described
     * again - by another job in the session, or by the same host that
     * built it. Hand it to the common path, which publishes a segment
     * only for what has actually CHANGED.
     *
     * This is not a job "merely naming its session". Hosts that have not
     * adopted PMIx_server_register_session describe a session only this
     * way, so refusing here would mean they could never update one. What
     * keeps the cost down is the comparison, not the source: every job
     * in a session carries the same array, and restating what the
     * session already says publishes nothing. */
    if (sesh->described ||
        NULL != pmix_gds_shmem3_chain_head(&sesh->segments)) {
        return pmix_gds_shmem3_session_describe(sesh, job, info, ninfo);
    }

    /* The session's own record learns it too, so a copy made for another
     * user's job later starts from it - see pmix_gds_shmem3_session_t.uid */
    rc = pmix_gds_shmem3_session_record(sid, info, ninfo);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    return pmix_gds_shmem3_store_session_info(job, sesh, val);
}

/* Write a session array into the session's BUILD slot.
 *
 * Split out of the above so an update can reuse it: an update has just
 * created a segment of its own and must not be turned away by the
 * already-described guard, which is about a job repeating what the
 * session already holds. */
pmix_status_t
pmix_gds_shmem3_store_session_info(
    pmix_gds_shmem3_job_t *job,
    pmix_gds_shmem3_session_t *sesh,
    pmix_value_t *val
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_info_t *const info = (pmix_info_t *)val->data.darray->array;

    pmix_tma_t *const tma = pmix_gds_shmem3_get_session_tma(job);
    const size_t heldback = pmix_gds_shmem3_heldback_count();
    pmix_list_t *ncache = PMIX_NEW(pmix_list_t, tma);
    if (PMIX_UNLIKELY(!ncache)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        return rc;
    }

    const size_t size = val->data.darray->size;
    for (size_t j = 1; j < size; j++) {
        PMIX_GDS_SHMEM3_VVOUT(
            "%s:%s key=%s", __func__,
            PMIX_NAME_PRINT(&pmix_globals.myid),
            info[j].key
        );
        if (PMIX_CHECK_KEY(&info[j], PMIX_NODE_INFO_ARRAY)) {
            rc = store_node_array(&info[j].value, ncache);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                goto out;
            }
        }
        else {
            /* a value whose payload lives outside it cannot be shared -
             * see pmix_gds_shmem3_segment_can_hold() */
            if (pmix_gds_shmem3_hold_back(&info[j].value)) {
                continue;
            }
            pmix_kval_t *kval = newkval(info[j].key, tma);
            if (PMIX_UNLIKELY(!kval)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                goto out;
            }
            rc = pmix_bfrops_base_tma_value_xfer(kval->value, &info[j].value, tma);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kval);
                goto out;
            }
            pmix_list_append(sesh->smdata->sessioninfo, &kval->super);
        }
    }

    pmix_gds_shmem3_nodeinfo_t *ni;
    while ((ni = (pmix_gds_shmem3_nodeinfo_t *)pmix_list_remove_first(ncache))) {
        pmix_list_append(sesh->smdata->nodeinfo, &ni->super);
    }
    if (heldback != pmix_gds_shmem3_heldback_count()) {
        sesh->smdata->incomplete = true;
    }
    /* The session's data is in its segment now, so no later source may
     * write it - see the first-writer-wins note above. */
    sesh->described = true;
out:
    PMIX_LIST_DESTRUCT(ncache);
    return rc;
}

pmix_status_t
pmix_gds_shmem3_store_qualified(
    pmix_hash_table_t *ht,
    pmix_rank_t rank,
    pmix_value_t *value,
    pmix_keyindex_t *kidx
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_tma_t *const tma = pmix_obj_get_tma(&ht->super);
    // The value contains a pmix_data_array_t whose first position contains the
    // key-value being stored, followed by one or more qualifiers. These data
    // can arrive from a peer, so check the shape before indexing it: an empty
    // array would read info[0] out of bounds and ask for SIZE_MAX qualifiers.
    pmix_info_t *info;
    size_t ninfo;
    if (PMIX_UNLIKELY(!pmix_gds_base_info_array(value, &info, &ninfo) ||
                      0 == ninfo)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }
    // This does not need to use the TMA since its contents are later copied in
    // hash_store() using a TMA. This is just temporary storage.
    const size_t nquals = ninfo - 1;

    pmix_info_t *quals = pmix_bfrops_base_tma_info_create(nquals, tma);
    for (size_t i = 1; i < ninfo; i++) {
        rc = pmix_bfrops_base_tma_info_xfer(&quals[i - 1], &info[i], tma);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            goto out;
        }
        // Every entry after the first is a qualifier, whether or not the
        // sender marked it - and pmix_hash_store() takes only the marked
        // ones. Mark it AFTER the xfer, which copies the source's flags
        // over the destination's.
        pmix_bfrops_base_tma_info_qualifier(&quals[i - 1], tma);
    }
    // Extract the primary value.
    pmix_kval_t *kv = PMIX_NEW(pmix_kval_t, tma);
    if (PMIX_UNLIKELY(!kv)) {
        rc = PMIX_ERR_NOMEM;
        PMIX_ERROR_LOG(rc);
        goto out;
    }
    kv->key = info[0].key;
    kv->value = &info[0].value;
    // Store the result.
    rc = pmix_hash_store(ht, rank, kv, quals, nquals, kidx);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
    }
out:
    pmix_bfrops_base_tma_info_free(quals, nquals, tma);
    return rc;
}

/* One of a job's layout entries, into the job segment being built: a
 * PMIX_NODE_INFO_ARRAY, PMIX_APP_INFO_ARRAY or PMIX_PROC_INFO_ARRAY,
 * filed exactly where the registration's build files the same entry.
 * For server_add_job_data(), which publishes a revision of the layout
 * in a segment of its own. */
pmix_status_t
pmix_gds_shmem3_store_layout_entry(
    pmix_gds_shmem3_job_t *job,
    pmix_kval_t *kv
) {
    if (PMIX_CHECK_KEY(kv, PMIX_NODE_INFO_ARRAY)) {
        return store_node_array(kv->value, job->smdata->nodeinfo);
    }
    if (PMIX_CHECK_KEY(kv, PMIX_APP_INFO_ARRAY)) {
        return store_app_array(job, kv->value);
    }
    if (PMIX_CHECK_KEY(kv, PMIX_PROC_INFO_ARRAY)) {
        return store_proc_data(job, kv);
    }
    return PMIX_ERR_BAD_PARAM;
}

pmix_status_t
pmix_gds_shmem3_store_local_job_data_in_shmem3(
    pmix_gds_shmem3_job_t *job,
    pmix_list_t *job_data
) {
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_hash_table_t *const local_ht = job->smdata->local_hashtab;
    pmix_tma_t *const tma = pmix_obj_get_tma(&local_ht->super);
    const size_t heldback = pmix_gds_shmem3_heldback_count();

    pmix_kval_t *kvi;
    PMIX_LIST_FOREACH (kvi, job_data, pmix_kval_t) {
        PMIX_GDS_SHMEM3_VVOUT("%s: key=%s", __func__, kvi->key);
        // We support the following data array keys.
        if (PMIX_CHECK_KEY(kvi, PMIX_APP_INFO_ARRAY)) {
            rc = store_app_array(job, kvi->value);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(kvi, PMIX_NODE_INFO_ARRAY)) {
            rc = store_node_array(
                kvi->value, job->smdata->nodeinfo
            );
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(kvi, PMIX_PROC_INFO_ARRAY)) {
            rc = store_proc_data(job, kvi);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (PMIX_CHECK_KEY(kvi, PMIX_SESSION_INFO_ARRAY)) {
            rc = pmix_gds_shmem3_store_session_array(job, kvi->value);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
        else if (pmix_gds_shmem3_hold_back(kvi->value)) {
            /* left in the server's own datastore - see
             * pmix_gds_shmem3_segment_can_hold() */
            continue;
        }
        else {
            pmix_kval_t *kv = newkval(kvi->key, tma);
            if (PMIX_UNLIKELY(!kv)) {
                rc = PMIX_ERR_NOMEM;
                PMIX_ERROR_LOG(rc);
                break;
            }

            rc = pmix_bfrops_base_tma_value_xfer(kv->value, kvi->value, tma);
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_RELEASE(kv);
                PMIX_ERROR_LOG(rc);
                break;
            }
            rc = pmix_hash_store(
                local_ht, PMIX_RANK_WILDCARD, kv, NULL, 0, job->smdata->keyindex
            );
            if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
                PMIX_RELEASE(kv);
                PMIX_ERROR_LOG(rc);
                break;
            }
        }
    }
    if (heldback != pmix_gds_shmem3_heldback_count()) {
        job->smdata->incomplete = true;
    }
    if (PMIX_SUCCESS == rc) {
        // Segments are ready for use.
        pmix_gds_shmem3_set_status(
            job, PMIX_GDS_SHMEM3_JOB_ID,
            PMIX_GDS_SHMEM3_READY_FOR_USE
        );
        pmix_gds_shmem3_set_status(
            job, PMIX_GDS_SHMEM3_SESSION_ID,
            PMIX_GDS_SHMEM3_READY_FOR_USE
        );
        /* Both segments become readable here, whole. Until now they
         * were described only by the build fields, which no reader
         * touches. The job's goes first: a client told about the session
         * before the job would find a job tracker with nothing in it. */
        rc = pmix_gds_shmem3_publish_job_segment(job);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            /* the job's is not readable, so neither is the session's
             * made readable after it: the caller is told, and no client
             * is described a job with nothing in it */
            PMIX_ERROR_LOG(rc);
            return rc;
        }
        rc = pmix_gds_shmem3_publish_session_segment(job->session);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
        }
    }
    return rc;
}

/*
 * vim: ft=cpp ts=4 sts=4 sw=4 expandtab
 */
