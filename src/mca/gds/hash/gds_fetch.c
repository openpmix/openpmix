/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2018-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#include <time.h>

#include "pmix_common.h"

#include "src/class/pmix_list.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/pcompress/base/base.h"
#include "src/mca/pmdl/pmdl.h"
#include "src/mca/preg/preg.h"
#include "src/mca/ptl/base/base.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_hash.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"

#include "gds_hash.h"
#include "src/mca/gds/base/base.h"

pmix_status_t pmix_gds_hash_xfer_sessioninfo(pmix_peer_t *peer,
                                             pmix_session_t *sptr,
                                             const char *key,
                                             pmix_list_t *kvs)
{
    size_t n;
    pmix_kval_t *kv, *kp2;
    pmix_info_t *iptr;
    pmix_list_t *sessionlist = &sptr->sessioninfo;
    uint32_t sid = sptr->session;
    pmix_status_t rc;

    if (NULL == key) {
        if (PMIX_PEER_IS_EARLIER(peer, 4, 2, 0)) {
            /* we can only transfer the data as independent values */
            PMIX_LIST_FOREACH(kv, sessionlist, pmix_kval_t) {
                kp2 = PMIX_NEW(pmix_kval_t);
                kp2->key = strdup(kv->key);
                PMIX_VALUE_XFER(rc, kp2->value, kv->value);
                if (PMIX_SUCCESS != rc) {
                    PMIX_RELEASE(kp2);
                    return rc;
                }
                pmix_list_append(kvs, &kp2->super);
            }
        } else {
            /* we return it as an info array */
            PMIX_KVAL_NEW(kp2, PMIX_SESSION_INFO_ARRAY);
            if (NULL == kp2) {
                return PMIX_ERR_NOMEM;
            }
            n = pmix_list_get_size(sessionlist) + 1;
            PMIX_DATA_ARRAY_CREATE(kp2->value->data.darray, n, PMIX_INFO);
            if (NULL == kp2->value->data.darray) {
                PMIX_RELEASE(kp2);
                return PMIX_ERR_NOMEM;
            }
            /* set the type only once the array is really there, so a
             * failure here does not leave behind a value that claims to
             * be a data array and is not */
            kp2->value->type = PMIX_DATA_ARRAY;
            iptr = (pmix_info_t*)kp2->value->data.darray->array;
            /* first element will be the session id */
            PMIX_INFO_LOAD(&iptr[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
            /* populate the rest of the array */
            n = 1;
            PMIX_LIST_FOREACH(kv, sessionlist, pmix_kval_t) {
                PMIX_LOAD_KEY(iptr[n].key, kv->key);
                rc = PMIx_Value_xfer(&iptr[n].value, kv->value);
                if (PMIX_SUCCESS != rc) {
                    PMIX_RELEASE(kp2);
                    return rc;
                }
                ++n;
            }
            pmix_list_append(kvs, &kp2->super);
        }
        return PMIX_SUCCESS;
    }

    /* we were given a specific key. The session's id is not one of its
     * values but its name, so it is answered from the object - and only
     * for a named session: one a job holds alone has no id to give */
    if (PMIx_Check_key(key, PMIX_SESSION_ID)) {
        if (UINT32_MAX == sid) {
            return PMIX_ERR_NOT_FOUND;
        }
        PMIX_KVAL_NEW(kp2, PMIX_SESSION_ID);
        if (NULL == kp2) {
            return PMIX_ERR_NOMEM;
        }
        rc = PMIx_Value_load(kp2->value, &sid, PMIX_UINT32);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(kp2);
            return rc;
        }
        pmix_list_append(kvs, &kp2->super);
        return PMIX_SUCCESS;
    }
    PMIX_LIST_FOREACH(kv, sessionlist, pmix_kval_t) {
        if (PMIX_CHECK_KEY(kv, key)) {
            kp2 = PMIX_NEW(pmix_kval_t);
            kp2->key = strdup(kv->key);
            PMIX_VALUE_XFER(rc, kp2->value, kv->value);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(kp2);
                return rc;
            }
            pmix_list_append(kvs, &kp2->super);
            return PMIX_SUCCESS;
        }
    }

    return PMIX_ERR_NOT_FOUND;
}

pmix_status_t pmix_gds_hash_fetch_sessioninfo(pmix_peer_t *peer,
                                              const char *key,
                                              pmix_job_t *trk,
                                              pmix_info_t *info, size_t ninfo,
                                              pmix_list_t *kvs)
{
    size_t n;
    pmix_status_t rc;
    uint32_t sid = UINT32_MAX;
    bool named = false;
    pmix_session_t *sptr;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "FETCHING SESSION INFO");

    /* scan for the session ID to identify
     * which session they are asking about */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_SESSION_ID)) {
            rc = PMIx_Value_get_number(&info[n].value, &sid, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            named = true;
            break;
        }
    }

    /* A session the get names only qualifies it: it does not say the job
     * is in that session, so it is looked up on its own (a NULL tracker
     * searches the list) and the job keeps the session it has. With none
     * named - or UINT32_MAX, which names none - the job's own session
     * answers: the named one it is bound to, or the one it holds alone
     * when its description named none */
    if (named && UINT32_MAX != sid) {
        sptr = pmix_gds_hash_check_session(NULL, sid, false);
    } else {
        sptr = pmix_gds_hash_check_session(trk, UINT32_MAX, false);
    }
    if (NULL == sptr) {
        return PMIX_ERR_NOT_FOUND;
    }

    /* capture the info */
    rc = pmix_gds_hash_xfer_sessioninfo(peer, sptr, key, kvs);
    return rc;
}

pmix_status_t pmix_gds_hash_fetch_nodeinfo(pmix_peer_t *peer,
                                           const char *key,  pmix_list_t *tgt,
                                           pmix_info_t *info, size_t ninfo,
                                           pmix_list_t *kvs)
{
    size_t n, nds;
    pmix_status_t rc;
    uint32_t nid = UINT32_MAX;
    char *hostname = NULL;
    bool found = false;
    pmix_nodeinfo_t *nd, *ndptr;
    pmix_kval_t *kv, *kp2;
    pmix_data_array_t *darray;
    pmix_info_t *iptr;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "FETCHING NODE INFO WITH KEY %s",
                        (NULL == key) ? "NULL" : key);

    /* scan for the nodeID or hostname to identify
     * which node they are asking about */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_NODEID)) {
            rc = PMIx_Value_get_number(&info[n].value, &nid, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            found = true;
            break;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_HOSTNAME)) {
            /* this qualifier is whatever the application passed to
             * PMIx_Get; a non-string here would be handed to strcmp */
            if (PMIX_STRING != info[n].value.type) {
                return PMIX_ERR_TYPE_MISMATCH;
            }
            hostname = info[n].value.data.string;
            found = true;
            break;
        }
    }
    if (!found) {
        /* if the key is NULL, then they want all the info from
         * all nodes */
        if (NULL == key) {
            PMIX_LIST_FOREACH (nd, tgt, pmix_nodeinfo_t) {
                kv = PMIX_NEW(pmix_kval_t);
                /* if the peer's version is earlier than v3.1, then the
                 * info must be provided as a data_array with a key
                 * of the node's name as earlier versions don't understand
                 * node_info arrays */
                if (PMIX_PEER_IS_EARLIER(peer, 3, 1, 0)) {
                    if (NULL == nd->hostname) {
                        /* skip this one */
                        continue;
                    }
                    kv->key = strdup(nd->hostname);
                } else {
                    /* everyone else uses a node_info array */
                    kv->key = strdup(PMIX_NODE_INFO_ARRAY);
                }
                kv->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
                if (NULL == kv->value) {
                    PMIX_RELEASE(kv);
                    return PMIX_ERR_NOMEM;
                }
                nds = pmix_list_get_size(&nd->info);
                if (NULL != nd->hostname) {
                    ++nds;
                }
                if (UINT32_MAX != nd->nodeid) {
                    ++nds;
                }
                PMIX_DATA_ARRAY_CREATE(darray, nds, PMIX_INFO);
                if (NULL == darray) {
                    PMIX_RELEASE(kv);
                    return PMIX_ERR_NOMEM;
                }
                iptr = (pmix_info_t *) darray->array;
                n = 0;
                if (NULL != nd->hostname) {
                    PMIX_INFO_LOAD(&iptr[n], PMIX_HOSTNAME, nd->hostname, PMIX_STRING);
                    ++n;
                }
                if (UINT32_MAX != nd->nodeid) {
                    PMIX_INFO_LOAD(&iptr[n], PMIX_NODEID, &nd->nodeid, PMIX_UINT32);
                    ++n;
                }
                PMIX_LIST_FOREACH (kp2, &nd->info, pmix_kval_t) {
                    pmix_output_verbose(12, pmix_gds_base_framework.framework_output,
                                        "%s gds:hash:fetch_nodearray adding key %s",
                                        PMIX_NAME_PRINT(&pmix_globals.myid), kp2->key);
                    PMIX_LOAD_KEY(iptr[n].key, kp2->key);
                    rc = PMIx_Value_xfer(&iptr[n].value, kp2->value);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DATA_ARRAY_FREE(darray);
                        PMIX_RELEASE(kv);
                        return rc;
                    }
                    ++n;
                }
                kv->value->data.darray = darray;
                kv->value->type = PMIX_DATA_ARRAY;
                pmix_list_append(kvs, &kv->super);
            }
            return PMIX_SUCCESS;
        }
        /* assume they want it from this node */
        hostname = pmix_globals.hostname;
    }

    /* scan the list of nodes to find the matching entry */
    nd = NULL;
    if (UINT32_MAX!= nid) {
        PMIX_LIST_FOREACH (ndptr, tgt, pmix_nodeinfo_t) {
            if (UINT32_MAX != ndptr->nodeid &&
                nid == ndptr->nodeid) {
                nd = ndptr;
                break;
            }
        }
    } else if (NULL != hostname) {
        nd = pmix_gds_hash_check_nodename(tgt, hostname);
    }
    if (NULL == nd) {
        // the node is not present in the job, which means
        // there were no procs on that node - or the node
        // is unknown, which would indicate an error in
        // specifying it
        return PMIX_ERR_NOT_FOUND;
    }

    /* if they want it all, give it to them */
    if (NULL == key) {
        kv = PMIX_NEW(pmix_kval_t);
        /* if the proc's version is earlier than v3.1, then the
         * info must be provided as a data_array with a key
         * of the node's name as earlier versions don't understand
         * node_info arrays */
        if (PMIX_PEER_IS_EARLIER(peer, 3, 1, 0)) {
            if (NULL == nd->hostname) {
                kv->key = strdup(pmix_globals.hostname);
            } else {
                kv->key = strdup(nd->hostname);
            }
        } else {
            /* everyone else uses a node_info array */
            kv->key = strdup(PMIX_NODE_INFO_ARRAY);
        }
        kv->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
        if (NULL == kv->value) {
            PMIX_RELEASE(kv);
            return PMIX_ERR_NOMEM;
        }
        nds = pmix_list_get_size(&nd->info);
        if (NULL != nd->hostname) {
            ++nds;
        }
        if (UINT32_MAX != nd->nodeid) {
            ++nds;
        }
        PMIX_DATA_ARRAY_CREATE(darray, nds, PMIX_INFO);
        if (NULL == darray) {
            PMIX_RELEASE(kv);
            return PMIX_ERR_NOMEM;
        }
        iptr = (pmix_info_t *) darray->array;
        n = 0;
        if (NULL != nd->hostname) {
            PMIX_INFO_LOAD(&iptr[n], PMIX_HOSTNAME, nd->hostname, PMIX_STRING);
            ++n;
        }
        if (UINT32_MAX != nd->nodeid) {
            PMIX_INFO_LOAD(&iptr[n], PMIX_NODEID, &nd->nodeid, PMIX_UINT32);
            ++n;
        }
        PMIX_LIST_FOREACH (kp2, &nd->info, pmix_kval_t) {
            pmix_output_verbose(12, pmix_gds_base_framework.framework_output,
                                "%s gds:hash:fetch_nodearray adding key %s",
                                PMIX_NAME_PRINT(&pmix_globals.myid), kp2->key);
            PMIX_LOAD_KEY(iptr[n].key, kp2->key);
            rc = PMIx_Value_xfer(&iptr[n].value, kp2->value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_DATA_ARRAY_FREE(darray);
                PMIX_RELEASE(kv);
                return rc;
            }
            ++n;
        }
        kv->value->data.darray = darray;
        kv->value->type = PMIX_DATA_ARRAY;
        pmix_list_append(kvs, &kv->super);
        return PMIX_SUCCESS;
    }

    /* the node's own name and id are not on its info list */
    rc = pmix_gds_base_node_identity(key, nd->hostname, nd->nodeid, kvs);
    if (PMIX_ERR_NOT_FOUND != rc) {
        return rc;
    }

    /* scan the info list of this node to find the key they want */
    rc = PMIX_ERR_DATA_VALUE_NOT_FOUND;
    PMIX_LIST_FOREACH (kp2, &nd->info, pmix_kval_t) {
        if (PMIX_CHECK_KEY(kp2, key)) {
            pmix_output_verbose(12, pmix_gds_base_framework.framework_output,
                                "%s gds:hash:fetch_nodearray adding key %s",
                                PMIX_NAME_PRINT(&pmix_globals.myid), kp2->key);
            /* since they only asked for one key, return just that value */
            kv = PMIX_NEW(pmix_kval_t);
            kv->key = strdup(kp2->key);
            kv->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
            if (NULL == kv->value) {
                PMIX_RELEASE(kv);
                return PMIX_ERR_NOMEM;
            }
            rc = PMIx_Value_xfer(kv->value, kp2->value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kv);
                return rc;
            }
            pmix_list_append(kvs, &kv->super);
            break;
        }
    }
    return rc;
}

pmix_status_t pmix_gds_hash_fetch_appinfo(pmix_peer_t *peer,
                                          const char *key, pmix_list_t *tgt,
                                          pmix_info_t *info, size_t ninfo,
                                          pmix_list_t *kvs)
{
    size_t n, nds;
    pmix_status_t rc;
    uint32_t appnum;
    bool found = false;
    pmix_apptrkr_t *app, *apptr;
    pmix_kval_t *kv, *kp2;
    pmix_data_array_t *darray;
    pmix_info_t *iptr;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "FETCHING APP INFO WITH %d APPS",
                        (int) pmix_list_get_size(tgt));

    /* scan for the appnum to identify
     * which app they are asking about */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_APPNUM)) {
            rc = PMIx_Value_get_number(&info[n].value, &appnum, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
            found = true;
            break;
        }
    }
    if (!found) {
        /* if the key is NULL, then they want all the info from
         * all apps */
        if (NULL == key) {
            PMIX_LIST_FOREACH (apptr, tgt, pmix_apptrkr_t) {
                kv = PMIX_NEW(pmix_kval_t);
                kv->key = strdup(PMIX_APP_INFO_ARRAY);
                kv->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
                if (NULL == kv->value) {
                    PMIX_RELEASE(kv);
                    return PMIX_ERR_NOMEM;
                }
                nds = pmix_list_get_size(&apptr->appinfo) + 1;
                PMIX_DATA_ARRAY_CREATE(darray, nds, PMIX_INFO);
                if (NULL == darray) {
                    PMIX_RELEASE(kv);
                    return PMIX_ERR_NOMEM;
                }
                iptr = (pmix_info_t *) darray->array;
                n = 0;
                /* put in the appnum */
                PMIX_INFO_LOAD(&iptr[n], PMIX_APPNUM, &apptr->appnum, PMIX_UINT32);
                ++n;
                PMIX_LIST_FOREACH (kp2, &apptr->appinfo, pmix_kval_t) {
                    PMIX_LOAD_KEY(iptr[n].key, kp2->key);
                    rc = PMIx_Value_xfer(&iptr[n].value, kp2->value);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                        PMIX_DATA_ARRAY_FREE(darray);
                        PMIX_RELEASE(kv);
                        return rc;
                    }
                    ++n;
                }
                kv->value->data.darray = darray;
                kv->value->type = PMIX_DATA_ARRAY;
                pmix_list_append(kvs, &kv->super);
            }
            return PMIX_SUCCESS;
        }
        /* assume they are asking for our app */
        appnum = pmix_globals.appnum;
    }

    /* scan the list of apps to find the matching entry */
    app = NULL;
    PMIX_LIST_FOREACH (apptr, tgt, pmix_apptrkr_t) {
        if (appnum == apptr->appnum) {
            app = apptr;
            break;
        }
    }
    if (NULL == app) {
        return PMIX_ERR_NOT_FOUND;
    }

    /* see if they wanted to know something about a node that
     * is associated with this app */
    rc = pmix_gds_hash_fetch_nodeinfo(peer, key, &app->nodeinfo, info, ninfo, kvs);
    if (PMIX_ERR_DATA_VALUE_NOT_FOUND != rc &&
        PMIX_ERR_NOT_FOUND != rc) {
        return rc;
    }

    /* scan the info list of this app to generate the results */
    rc = PMIX_ERR_NOT_FOUND;
    PMIX_LIST_FOREACH (kv, &app->appinfo, pmix_kval_t) {
        if (NULL == key || PMIX_CHECK_KEY(kv, key)) {
            kp2 = PMIX_NEW(pmix_kval_t);
            kp2->key = strdup(kv->key);
            kp2->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
            if (NULL == kp2->value) {
                PMIX_RELEASE(kp2);
                return PMIX_ERR_NOMEM;
            }
            rc = PMIx_Value_xfer(kp2->value, kv->value);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                PMIX_RELEASE(kp2);
                return rc;
            }
            pmix_list_append(kvs, &kp2->super);
            rc = PMIX_SUCCESS;
            if (NULL != key) {
                break;
            }
        }
    }

    return rc;
}

/* The PMIx_Get visibility rule - see the "visibility" parameter of the
 * fetch in src/mca/gds/gds.h, and docs/how-things-work/data_scope.rst.
 *
 * This module keeps a process's data in two tables: "local", what it put
 * at PMIX_LOCAL scope, and "remote", what it put at PMIX_REMOTE scope -
 * a PMIX_GLOBAL put is stored in both. So the rule comes down to which
 * table a get may read: "local" for a target on this node, "remote" for
 * one on another node, and never the other. A PMIX_DATA_SCOPE that names
 * the location the target is not at reads neither. A target whose node
 * this module cannot tell reads both, local first, as before the rule. */

/* Does the rule govern this request at all? Job-level data (a wildcard
 * rank), a reserved key (the host's data about the job), a PMIX_INTERNAL
 * scope, and this process's own data are not anybody else's put data,
 * and are answered as before. */
static bool visibility_applies(const pmix_proc_t *proc, pmix_scope_t scope, const char *key)
{
    if (PMIX_SCOPE_UNDEF != scope && PMIX_LOCAL != scope &&
        PMIX_REMOTE != scope && PMIX_GLOBAL != scope) {
        return false;
    }
    if (NULL != key && PMIX_CHECK_RESERVED_KEY(key)) {
        return false;
    }
    if (PMIX_RANK_UNDEF == proc->rank) {
        return true;
    }
    if (!PMIX_RANK_IS_VALID(proc->rank)) {
        return false;
    }
    return !pmix_gds_base_is_me(proc);
}

/* Where a rank of this job is, relative to us: its PMIX_HOSTNAME, which
 * the host stated or store_map() derived from the maps, against ours. */
static pmix_gds_base_locality_t rank_locality(pmix_job_t *trk, pmix_rank_t rank)
{
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_gds_base_locality_t loc = PMIX_GDS_LOC_UNKNOWN;

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    if (PMIX_SUCCESS == pmix_hash_fetch(&trk->internal, rank, PMIX_HOSTNAME, NULL, 0, &kvs, NULL)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
        if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type) {
            loc = pmix_gds_base_host_locality(kv->value->data.string);
        }
    }
    PMIX_LIST_DESTRUCT(&kvs);
    return loc;
}

/* one named rank */
static pmix_status_t fetch_visible_rank(pmix_job_t *trk, pmix_rank_t rank,
                                        pmix_scope_t scope, const char *key,
                                        pmix_info_t *qualifiers, size_t nqual,
                                        pmix_list_t *kvs)
{
    const pmix_gds_base_locality_t loc = pmix_gds_base_locality_or_scope(rank_locality(trk, rank),
                                                                          scope);
    const size_t mark = pmix_list_get_size(kvs);
    pmix_hash_table_t *tables[2];
    size_t ntables = 0, n;
    pmix_list_t scratch;
    pmix_status_t rc;
    bool exists;

    /* A scope that contradicts where the target is finds nothing, and
     * nothing that arrives later will change that. Say so with the code
     * a server reads as "do not wait for it" (see pmix_server_get). */
    if (pmix_gds_base_scope_contradicts(scope, loc)) {
        return PMIX_ERR_EXISTS_OUTSIDE_SCOPE;
    }
    if (PMIX_GDS_LOC_REMOTE != loc) {
        tables[ntables++] = &trk->local;
    }
    if (PMIX_GDS_LOC_LOCAL != loc) {
        tables[ntables++] = &trk->remote;
    }

    if (PMIX_SCOPE_UNDEF == scope || PMIX_GLOBAL == scope) {
        /* what the host told us about this rank lives here */
        rc = pmix_hash_fetch(&trk->internal, rank, key, qualifiers, nqual, kvs, NULL);
        if (PMIX_ERR_NOMEM == rc) {
            return rc;
        }
        if (PMIX_SUCCESS == rc && NULL != key) {
            return PMIX_SUCCESS;
        }
    }
    for (n = 0; n < ntables; n++) {
        rc = pmix_hash_fetch(tables[n], rank, key, qualifiers, nqual, kvs, NULL);
        if (PMIX_ERR_NOMEM == rc) {
            return rc;
        }
        if (NULL != key && pmix_list_get_size(kvs) > mark) {
            return PMIX_SUCCESS;
        }
    }
    if (pmix_list_get_size(kvs) > mark) {
        return PMIX_SUCCESS;
    }
    if (PMIX_GDS_LOC_UNKNOWN == loc) {
        return PMIX_ERR_NOT_FOUND;
    }

    /* Nothing this process may see. Say whether the key is there all the
     * same: a server parks a get for a local target that misses, waiting
     * for the commit that will bring the key, and data that is there but
     * not shown to us is never going to arrive. */
    PMIX_CONSTRUCT(&scratch, pmix_list_t);
    rc = pmix_hash_fetch((PMIX_GDS_LOC_LOCAL == loc) ? &trk->remote : &trk->local, rank, key,
                         qualifiers, nqual, &scratch, NULL);
    exists = (0 < pmix_list_get_size(&scratch));
    PMIX_LIST_DESTRUCT(&scratch);
    if (PMIX_ERR_NOMEM == rc) {
        return rc;
    }
    return exists ? PMIX_ERR_EXISTS_OUTSIDE_SCOPE : PMIX_ERR_NOT_FOUND;
}

/* The filters a PMIX_RANK_UNDEF search hands pmix_hash_fetch_lowest_rank_if():
 * a rank whose node is unknown passes both, as it reads both tables. */
static bool keep_local(pmix_rank_t rank, void *ctx)
{
    return PMIX_GDS_LOC_REMOTE != rank_locality((pmix_job_t *) ctx, rank);
}

static bool keep_remote(pmix_rank_t rank, void *ctx)
{
    return PMIX_GDS_LOC_LOCAL != rank_locality((pmix_job_t *) ctx, rank);
}

/* Where a walk over a job's ranks has to stop: one past the highest
 * rank either table holds, or the job's size if that is larger. The
 * size alone is not enough - a host that shrinks a running job lowers
 * PMIX_JOB_SIZE without renumbering the ranks that remain, so a live
 * rank can sit at or above it. "t2" may be NULL. */
static pmix_rank_t job_rank_bound(pmix_job_t *trk, pmix_hash_table_t *t1,
                                  pmix_hash_table_t *t2)
{
    pmix_rank_t bound = trk->nptr->nprocs, r;

    r = pmix_hash_rank_bound(t1);
    if (bound < r) {
        bound = r;
    }
    if (NULL != t2) {
        r = pmix_hash_rank_bound(t2);
        if (bound < r) {
            bound = r;
        }
    }
    return bound;
}

/* PMIX_RANK_UNDEF: any rank of the namespace. The rule is applied rank by
 * rank - a local rank's "remote" table, and a remote rank's "local" one,
 * are never read - and a scope narrows the ranks searched: PMIX_LOCAL to
 * those on our node, PMIX_REMOTE to the others. A keyed search returns
 * the lowest-numbered rank that answers, job-level data first. */
static pmix_status_t fetch_visible_any(pmix_job_t *trk, pmix_scope_t scope,
                                       const char *key, pmix_info_t *qualifiers,
                                       size_t nqual, pmix_list_t *kvs)
{
    const size_t mark = pmix_list_get_size(kvs);
    pmix_gds_base_locality_t loc;
    pmix_status_t rc;
    pmix_rank_t rnk, bound;

    if (PMIX_SCOPE_UNDEF == scope || PMIX_GLOBAL == scope) {
        /* what the host said about the job, and about each rank */
        if (NULL != key) {
            rc = pmix_hash_fetch_lowest_rank(&trk->internal, PMIX_RANK_VALID, key,
                                             qualifiers, nqual, kvs, NULL);
            if (PMIX_SUCCESS == rc || PMIX_ERR_NOMEM == rc) {
                return rc;
            }
            rc = pmix_hash_fetch(&trk->internal, PMIX_RANK_WILDCARD, key, qualifiers, nqual,
                                 kvs, NULL);
            if (PMIX_SUCCESS == rc || PMIX_ERR_NOMEM == rc) {
                return rc;
            }
        } else {
            bound = job_rank_bound(trk, &trk->internal, NULL);
            for (rnk = 0; rnk < bound; rnk++) {
                rc = pmix_hash_fetch(&trk->internal, rnk, NULL, NULL, 0, kvs, NULL);
                if (PMIX_ERR_NOMEM == rc) {
                    return rc;
                }
            }
            rc = pmix_hash_fetch(&trk->internal, PMIX_RANK_WILDCARD, NULL, NULL, 0, kvs, NULL);
            if (PMIX_ERR_NOMEM == rc) {
                return rc;
            }
        }
    }

    if (NULL != key) {
        pmix_list_t lk, rk;
        pmix_kval_t *kv;
        pmix_status_t lrc = PMIX_ERR_NOT_FOUND, rrc = PMIX_ERR_NOT_FOUND;
        pmix_rank_t lrank = PMIX_RANK_INVALID, rrank = PMIX_RANK_INVALID;

        /* each table gives its lowest visible rank; the lower of the two
         * answers, so the result does not depend on which table holds it */
        PMIX_CONSTRUCT(&lk, pmix_list_t);
        PMIX_CONSTRUCT(&rk, pmix_list_t);
        if (PMIX_REMOTE != scope) {
            lrc = pmix_hash_fetch_lowest_rank_if(&trk->local, PMIX_RANK_VALID, key,
                                                 qualifiers, nqual, &lk, NULL,
                                                 keep_local, trk, &lrank);
        }
        if (PMIX_ERR_NOMEM != lrc && PMIX_LOCAL != scope) {
            rrc = pmix_hash_fetch_lowest_rank_if(&trk->remote, PMIX_RANK_VALID, key,
                                                 qualifiers, nqual, &rk, NULL,
                                                 keep_remote, trk, &rrank);
        }
        if (PMIX_ERR_NOMEM == lrc || PMIX_ERR_NOMEM == rrc) {
            PMIX_LIST_DESTRUCT(&lk);
            PMIX_LIST_DESTRUCT(&rk);
            return PMIX_ERR_NOMEM;
        }
        if (PMIX_SUCCESS == lrc && (PMIX_SUCCESS != rrc || lrank <= rrank)) {
            while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&lk))) {
                pmix_list_append(kvs, &kv->super);
            }
        } else if (PMIX_SUCCESS == rrc) {
            while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&rk))) {
                pmix_list_append(kvs, &kv->super);
            }
        }
        PMIX_LIST_DESTRUCT(&lk);
        PMIX_LIST_DESTRUCT(&rk);
        if (pmix_list_get_size(kvs) == mark) {
            /* Nothing we may see. If the key is here all the same, every
             * copy of it is one we may not see - hidden by where its
             * poster is, or outside the scope we asked with - so say so:
             * a server would otherwise park the request waiting for a key
             * that is already here and will never be shown to this
             * reader. A legacy key is unique to the job, so this is the
             * poster's copy. */
            PMIX_CONSTRUCT(&lk, pmix_list_t);
            lrc = pmix_hash_fetch_lowest_rank(&trk->local, PMIX_RANK_VALID, key,
                                              qualifiers, nqual, &lk, NULL);
            if (PMIX_SUCCESS != lrc && PMIX_ERR_NOMEM != lrc) {
                lrc = pmix_hash_fetch_lowest_rank(&trk->remote, PMIX_RANK_VALID, key,
                                                  qualifiers, nqual, &lk, NULL);
            }
            PMIX_LIST_DESTRUCT(&lk);
            if (PMIX_ERR_NOMEM == lrc) {
                return lrc;
            }
            if (PMIX_SUCCESS == lrc) {
                return PMIX_ERR_EXISTS_OUTSIDE_SCOPE;
            }
        }
    } else {
        /* "everything from every rank" is an aggregate: each rank gives
         * what this process may see of it, in rank order */
        rc = PMIX_SUCCESS;
        bound = job_rank_bound(trk, &trk->local, &trk->remote);
        for (rnk = 0; rnk < bound && PMIX_ERR_NOMEM != rc; rnk++) {
            loc = rank_locality(trk, rnk);
            if (pmix_gds_base_scope_contradicts(scope, loc)) {
                continue;
            }
            if (PMIX_GDS_LOC_REMOTE != loc) {
                rc = pmix_hash_fetch(&trk->local, rnk, NULL, NULL, 0, kvs, NULL);
            }
            if (PMIX_ERR_NOMEM != rc && PMIX_GDS_LOC_LOCAL != loc) {
                rc = pmix_hash_fetch(&trk->remote, rnk, NULL, NULL, 0, kvs, NULL);
            }
        }
        if (PMIX_ERR_NOMEM == rc) {
            return rc;
        }
    }
    return (pmix_list_get_size(kvs) > mark) ? PMIX_SUCCESS : PMIX_ERR_NOT_FOUND;
}

pmix_status_t pmix_gds_hash_fetch(struct pmix_peer_t *pr,
                                  const pmix_proc_t *proc, pmix_scope_t scope, bool copy,
                                  const char *key, pmix_info_t qualifiers[], size_t nqual,
                                  pmix_realm_t realm, bool visibility, pmix_list_t *kvs)
{
    pmix_peer_t *peer = (pmix_peer_t*)pr;
    pmix_job_t *trk;
    pmix_status_t rc;
    pmix_kval_t *kv, *kvptr;
    pmix_info_t *iptr;
    size_t n, ninfo, niptr;
    pmix_hash_table_t *ht;
    pmix_rank_t rnk, bound;
    pmix_list_t rkvs;
    bool sessioninfo = false;
    bool nodeinfo = false;
    bool appinfo = false;

    pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                        "%s pmix:gds:hash fetch %s for proc %s on scope %s on behalf of %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid), (NULL == key) ? "NULL" : key,
                        PMIX_NAME_PRINT(proc), PMIx_Scope_string(scope),
                        PMIX_PEER_PRINT(peer));


    PMIX_HIDE_UNUSED_PARAMS(copy);

    /* see if we have a tracker for this nspace - we will
     * if we already cached the job info for it. If we
     * didn't then we'll have no idea how to answer any
     * questions */
    trk = pmix_gds_hash_get_tracker(proc->nspace, false);
    if (NULL == trk) {
        /* let the caller know */
        return PMIX_ERR_INVALID_NAMESPACE;
    }

    /* if the rank is wildcard and the key is NULL, then
     * they are asking for a complete copy of the job-level
     * info for this nspace - retrieve it */
    if (NULL == key && PMIX_RANK_WILDCARD == proc->rank) {
        /* fetch all values from the hash table tied to rank=wildcard */
        rc = pmix_hash_fetch(&trk->internal, PMIX_RANK_WILDCARD, NULL, NULL, 0, kvs, NULL);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            return rc;
        }
        /* the fetch above is the whole of the job-level data: everything
         * the host gave us for the job is stored in "internal" under
         * PMIX_RANK_WILDCARD, whether it arrived at the top level of the
         * register_nspace info array or inside a PMIX_JOB_INFO_ARRAY */
        /* collect all the relevant session-level info */
        rc = pmix_gds_hash_fetch_sessioninfo(peer, NULL, trk, qualifiers, nqual, kvs);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            return rc;
        }
        /* collect the relevant node-level info */
        rc = pmix_gds_hash_fetch_nodeinfo(peer, NULL, &trk->nodeinfo, qualifiers, nqual, kvs);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            return rc;
        }
        /* collect the relevant app-level info */
        rc = pmix_gds_hash_fetch_appinfo(peer, NULL, &trk->apps, qualifiers, nqual, kvs);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            return rc;
        }
        /* finally, we need the job-level info for each rank in the job */
        bound = job_rank_bound(trk, &trk->internal, NULL);
        for (rnk = 0; rnk < bound; rnk++) {
            PMIX_CONSTRUCT(&rkvs, pmix_list_t);
            rc = pmix_hash_fetch(&trk->internal, rnk, NULL, NULL, 0, &rkvs, NULL);
            if (PMIX_ERR_NOMEM == rc) {
                PMIX_LIST_DESTRUCT(&rkvs);
                return rc;
            }
            if (0 == pmix_list_get_size(&rkvs)) {
                PMIX_DESTRUCT(&rkvs);
                continue;
            }
            ninfo = pmix_list_get_size(&rkvs);
            /* setup to return the result */
            PMIX_KVAL_NEW(kv, PMIX_PROC_INFO_ARRAY);
            if (NULL == kv) {
                PMIX_LIST_DESTRUCT(&rkvs);
                return PMIX_ERR_NOMEM;
            }
            niptr = ninfo + 1; // need space for the rank
            PMIX_DATA_ARRAY_CREATE(kv->value->data.darray, niptr, PMIX_INFO);
            if (NULL == kv->value->data.darray) {
                PMIX_RELEASE(kv);
                PMIX_LIST_DESTRUCT(&rkvs);
                return PMIX_ERR_NOMEM;
            }
            kv->value->type = PMIX_DATA_ARRAY;
            iptr = (pmix_info_t*)kv->value->data.darray->array;
            /* start with the rank */
            PMIX_INFO_LOAD(&iptr[0], PMIX_RANK, &rnk, PMIX_PROC_RANK);
            /* now transfer rest of data across */
            n = 1;
            PMIX_LIST_FOREACH(kvptr, &rkvs, pmix_kval_t) {
                PMIX_LOAD_KEY(iptr[n].key, kvptr->key);
                PMIx_Value_xfer(&iptr[n].value, kvptr->value);
                ++n;
            }
            /* add to the results */
            pmix_list_append(kvs, &kv->super);
            /* release the search result */
            PMIX_LIST_DESTRUCT(&rkvs);
        }
        return PMIX_SUCCESS;
    }

    /* Which realm answers this was decided before we were called - see
     * pmix_gds_base_request_realm(). This module used to work it out
     * again from the key and the three realm qualifiers, which is how
     * it came to disagree with the client about PMIX_JOB_INFO. */
    sessioninfo = (PMIX_REALM_SESSION == realm);
    nodeinfo = (PMIX_REALM_NODE == realm);
    appinfo = (PMIX_REALM_APP == realm);

    if (sessioninfo) {
        rc = pmix_gds_hash_fetch_sessioninfo(peer, key, trk, qualifiers, nqual, kvs);
        return rc;
    }

    if (!PMIX_RANK_IS_VALID(proc->rank)) {
        if (nodeinfo) {
            rc = pmix_gds_hash_fetch_nodeinfo(peer, key, &trk->nodeinfo, qualifiers, nqual, kvs);
            if (PMIX_SUCCESS != rc &&
                PMIX_ERR_NOT_FOUND != rc &&
                PMIX_RANK_WILDCARD == proc->rank) {
                /* need to check internal as we might have an older peer */
                ht = &trk->internal;
                goto doover;
            }
            return rc;
        } else if (appinfo) {
            rc = pmix_gds_hash_fetch_appinfo(peer, key, &trk->apps, qualifiers, nqual, kvs);
            if (PMIX_SUCCESS != rc && PMIX_RANK_WILDCARD == proc->rank) {
                /* need to check internal as we might have an older peer */
                ht = &trk->internal;
                goto doover;
            }
            return rc;
        }
    }

    /* A PMIx_Get of a process's put data: what this process may see of
     * it depends on where the target is. See fetch_visible_rank(). */
    if (visibility && visibility_applies(proc, scope, key)) {
        if (PMIX_RANK_UNDEF == proc->rank) {
            return fetch_visible_any(trk, scope, key, qualifiers, nqual, kvs);
        }
        return fetch_visible_rank(trk, proc->rank, scope, key, qualifiers, nqual, kvs);
    }

    /* fetch from the corresponding hash table - note that
     * we always provide a copy as we don't support
     * shared memory */
    /* PMIX_GLOBAL starts on the internal table and walks outward through
     * the "doover" logic below, so it belongs to the first arm only -
     * naming it again on the local arm selects nothing. */
    if (PMIX_INTERNAL == scope ||
        PMIX_SCOPE_UNDEF == scope ||
        PMIX_GLOBAL == scope ||
        PMIX_RANK_WILDCARD == proc->rank) {
        ht = &trk->internal;
    } else if (PMIX_LOCAL == scope) {
        ht = &trk->local;
    } else if (PMIX_REMOTE == scope) {
        ht = &trk->remote;
    } else {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return PMIX_ERR_BAD_PARAM;
    }

doover:
    /* if rank=PMIX_RANK_UNDEF, then we need to search all
     * known ranks for this nspace as any one of them could
     * be the source */
    if (PMIX_RANK_UNDEF == proc->rank) {
        if (NULL != key) {
            /* Any rank could be the source, so this is a search. Let the
             * datastore walk the entries it actually holds once, rather
             * than asking it for every rank the job could have: an
             * un-fenced client's "local" and "remote" tables are empty,
             * and probing each of them nprocs times is where a
             * PMIx_Get(NULL, key) spends its time at scale. The helper
             * returns the lowest-numbered match, which is what the
             * ascending loop this replaces produced. */
            rc = pmix_hash_fetch_lowest_rank(ht, PMIX_RANK_VALID, key,
                                             qualifiers, nqual, kvs, NULL);
            if (PMIX_ERR_NOMEM == rc) {
                return rc;
            }
            if (PMIX_SUCCESS == rc) {
                return rc;
            }
        } else {
            /* "everything from every rank" is an aggregate, not a
             * search: each rank contributes, and the order they land in
             * the list is visible to the caller. Keep collecting them in
             * rank order. */
            bound = job_rank_bound(trk, ht, NULL);
            for (rnk = 0; rnk < bound; rnk++) {
                rc = pmix_hash_fetch(ht, rnk, key, qualifiers, nqual, kvs, NULL);
                if (PMIX_ERR_NOMEM == rc) {
                    return rc;
                }
            }
        }
        /* Job-level data is filed under no rank at all - it lives in
         * "internal" under PMIX_RANK_WILDCARD - so neither pass above can
         * see it, and an UNDEF rank means "anything in this nspace" rather
         * than "any rank in this nspace". Ask for it here.
         *
         * Only on the pass that is actually reading that table, though.
         * The doover below returns here for "local" and then "remote",
         * and job data is in neither; repeating the fetch each time round
         * would append the same value three times, and the client's
         * process_values() reads a count above one as "an aggregate of
         * everything this proc put" - so the application would be handed
         * a PMIX_DATA_ARRAY of duplicates where it asked for a scalar. */
        if (ht == &trk->internal) {
            if (NULL == key) {
                rc = pmix_hash_fetch(&trk->internal, PMIX_RANK_WILDCARD, NULL,
                                     NULL, 0, kvs, NULL);
            } else {
                rc = pmix_hash_fetch(&trk->internal, PMIX_RANK_WILDCARD, key,
                                     qualifiers, nqual, kvs, NULL);
                if (PMIX_SUCCESS == rc) {
                    return rc;
                }
            }
        } else {
            rc = PMIX_ERR_NOT_FOUND;
        }
    } else {
        rc = pmix_hash_fetch(ht, proc->rank, key, qualifiers, nqual, kvs, NULL);
    }
    if (PMIX_SUCCESS == rc) {
        if (NULL != key && PMIX_CHECK_RESERVED_KEY(key)) {
            // there is no need to check other scopes for
            // reserved keys
            return PMIX_SUCCESS;
        }
        if (PMIX_GLOBAL == scope) {
            if (ht == &trk->local) {
                /* need to do this again for the remote data */
                ht = &trk->remote;
                goto doover;
            } else if (ht == &trk->internal) {
                /* check local */
                ht = &trk->local;
               goto doover;
            }
        }
    } else {
        if (PMIX_GLOBAL == scope || PMIX_SCOPE_UNDEF == scope) {
            if (ht == &trk->internal) {
                /* need to also try the local data */
                ht = &trk->local;
                goto doover;
            } else if (ht == &trk->local) {
                /* need to also try the remote data */
                ht = &trk->remote;
                goto doover;
            }
        }
    }
    if (0 == pmix_list_get_size(kvs)) {
        /* if we didn't find it and the rank was valid, then
         * check to see if the data exists in a different scope.
         * This is done to avoid having the process go into a
         * timeout wait when the data will never appear within
         * the specified scope */
        if (PMIX_RANK_IS_VALID(proc->rank)) {
            if (PMIX_LOCAL == scope) {
                /* check the remote scope */
                rc = pmix_hash_fetch(&trk->remote, proc->rank, key, qualifiers, nqual, kvs, NULL);
                if (PMIX_SUCCESS == rc || 0 < pmix_list_get_size(kvs)) {
                    while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(kvs))) {
                        PMIX_RELEASE(kv);
                    }
                    rc = PMIX_ERR_EXISTS_OUTSIDE_SCOPE;
                } else {
                    rc = PMIX_ERR_NOT_FOUND;
                }
            } else if (PMIX_REMOTE == scope) {
                /* check the local scope */
                rc = pmix_hash_fetch(&trk->local, proc->rank, key, qualifiers, nqual, kvs, NULL);
                if (PMIX_SUCCESS == rc || 0 < pmix_list_get_size(kvs)) {
                    while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(kvs))) {
                        PMIX_RELEASE(kv);
                    }
                    rc = PMIX_ERR_EXISTS_OUTSIDE_SCOPE;
                } else {
                    rc = PMIX_ERR_NOT_FOUND;
                }
            }
        } else {
            rc = PMIX_ERR_NOT_FOUND;
        }
    } else {
        // since we found something, the fetch is a success.
        // We need to set the status here because the fetch on the
        // last scope we tried might not have succeeded, but
        // we found things in an earlier scope we tried
        rc = PMIX_SUCCESS;
    }

    return rc;
}

pmix_status_t pmix_gds_hash_fetch_arrays(struct pmix_peer_t *pr, pmix_buffer_t *reply)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_namespace_t *ns = peer->nptr;
    pmix_job_t *trk;
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_status_t rc;

    if (!PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        /* this function is only available on servers */
        PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
        return PMIX_ERR_NOT_SUPPORTED;
    }

     pmix_output_verbose(2, pmix_gds_base_framework.framework_output,
                "%s pmix:gds:hash fetch arrays for proc [%s:%u]",
                PMIX_NAME_PRINT(&pmix_globals.myid),
                peer->info->pname.nspace, peer->info->pname.rank);

    /* see if we have a tracker for this nspace - we will
     * if we already cached the job info for it. If we
     * didn't then we'll have no idea how to answer any
     * questions */
    trk = pmix_gds_hash_get_tracker(ns->nspace, false);
    if (NULL == trk) {
        /* let the caller know */
        return PMIX_ERR_INVALID_NAMESPACE;
    }
    PMIX_CONSTRUCT(&kvs, pmix_list_t);

    rc = pmix_gds_hash_fetch_sessioninfo(peer, NULL, trk, NULL, 0, &kvs);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_LIST_DESTRUCT(&kvs);
        return rc;
    }

    rc = pmix_gds_hash_fetch_nodeinfo(peer, NULL, &trk->nodeinfo, NULL, 0, &kvs);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_LIST_DESTRUCT(&kvs);
        return rc;
    }

    rc = pmix_gds_hash_fetch_appinfo(peer, NULL, &trk->apps, NULL, 0, &kvs);
    if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_LIST_DESTRUCT(&kvs);
        return rc;
    }

    /* pack the results - each kval was removed from the list, so it is
     * ours to release once it has been packed */
    while (NULL != (kv = (pmix_kval_t*)pmix_list_remove_first(&kvs))) {
        PMIX_BFROPS_PACK(rc, peer, reply, kv, 1, PMIX_KVAL);
        PMIX_RELEASE(kv);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            break;
        }
    }
    PMIX_LIST_DESTRUCT(&kvs);
    return rc;
}
