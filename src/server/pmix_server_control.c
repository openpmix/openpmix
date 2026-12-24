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

/* The directive and service commands a client or tool issues to its host
 * through us: query, log, allocation requests, job control, monitoring,
 * credential get and validate, session control, resource blocks, and the
 * job-data cache refresh. Each unpacks the request, hands it to the
 * matching pmix_host_server entry point, and leaves the reply to the
 * callback the switchyard supplied. */

#include "src/include/pmix_config.h"

#include "src/include/pmix_stdint.h"

#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_TIME_H
#    include <time.h>
#endif

#include "src/class/pmix_hash_table.h"
#include "src/class/pmix_list.h"
#include "src/common/pmix_attributes.h"
#include "src/common/pmix_monitor.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/plog/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/mca/psensor/psensor.h"
#include "src/runtime/pmix_rte.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_show_help.h"

#include "pmix_server_ops.h"
#include "src/client/pmix_client_ops.h"

pmix_status_t pmix_server_query(pmix_peer_t *peer, pmix_buffer_t *buf,
                                pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_query_caddy_t *cd;
    size_t n;

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "recvd query from client");

    cd = PMIX_NEW(pmix_query_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbfunc = cbfunc;
    cd->cbdata = cbdata;  // this is the pmix_server_caddy_t we were given
    /* unpack the number of queries */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->nqueries, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }
    /* the buffer must hold that many packed elements before the count
     * sizes an allocation - see pmix_bfrop_count_fits() */
    cnt = cd->nqueries;
    if (!pmix_bfrop_count_fits(buf, cd->nqueries, PMIX_QUERY)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(cd);
        return rc;
    }
    /* unpack the queries */
    if (0 < cd->nqueries) {
        PMIX_QUERY_CREATE(cd->queries, cd->nqueries);
        if (NULL == cd->queries) {
            rc = PMIX_ERR_NOMEM;
            PMIX_RELEASE(cd);
            return rc;
        }
        cnt = cd->nqueries;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->queries, &cnt, PMIX_QUERY);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(cd);
            return rc;
        }
    }
    /* the query is answered on behalf of the requester: a query that names
     * no namespace is about the requester's own job, and the host is told
     * who is asking - its proc and, in every query's qualifiers, its uid
     * and gid */
    for (n = 0; n < cd->nqueries; n++) {
        rc = pmix_server_add_requester_id(peer, &cd->queries[n].qualifiers,
                                          &cd->queries[n].nqual);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(cd);
            return rc;
        }
    }
    PMIX_PROC_CREATE(cd->requestor, 1);
    if (NULL == cd->requestor) {
        PMIX_RELEASE(cd);
        return PMIX_ERR_NOMEM;
    }
    PMIX_LOAD_PROCID(cd->requestor, peer->info->pname.nspace, peer->info->pname.rank);
    PMIX_RETAIN(peer);
    cd->reqpeer = peer;
    PMIX_THREADSHIFT(cd, pmix_parse_localquery);
    return PMIX_SUCCESS;
}

static void localcbfn(pmix_status_t status, void *cbdata)
{
    pmix_shift_caddy_t *cb = (pmix_shift_caddy_t *) cbdata;

    if (NULL != cb->cbfunc.opcbfn) {
        cb->cbfunc.opcbfn(status, cb->cbdata);
    }
    PMIX_RELEASE(cb);
}

pmix_status_t pmix_server_log(pmix_peer_t *peer, pmix_buffer_t *buf,
                              pmix_op_cbfunc_t cbfunc,
                              void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_shift_caddy_t *cd;
    pmix_proc_t proc;
    time_t timestamp;
    size_t n, m;
    bool have_requestor = false;
    void *hostreq;

    pmix_output_verbose(2, pmix_plog_base_framework.framework_output,
                        "pmix:server recvd log from client");

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;

    cd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    if (PMIX_PEER_IS_EARLIER(peer, 3, 0, 0)) {
        /* zero is the sender's own "no timestamp" value, and the only
         * test applied below is "0 < timestamp" - a -1 sentinel would
         * read as a very large positive time on a platform whose
         * time_t is unsigned, and manufacture a garbage timestamp
         * directive for exactly the peers too old to have sent one */
        timestamp = 0;
    } else {
        /* unpack the timestamp */
        cnt = 1;
        PMIX_BFROPS_UNPACK(rc, peer, buf, &timestamp, &cnt, PMIX_TIME);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* unpack the number of data */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* the buffer must hold that many packed infos. This handler hands
     * (info, ninfo) to plog even when the unpack below is skipped, and
     * the directive count below is checked the same way */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    PMIX_INFO_CREATE(cd->info, cd->ninfo);
    /* the caddy owns this array and must release it when done */
    cd->infocopy = true;
    /* unpack the data */
    if (0 < cnt) {
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ndirs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    cnt = cd->ndirs;
    if (!pmix_bfrop_count_fits(buf, cd->ndirs, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* always add the source to the directives so we
     * can tell downstream if this gets "upcalled" to
     * our host for relay - and leave room for the requester,
     * which is added if we log the message ourselves */
    cd->ndirs = (size_t) cnt + 2;
    /* if a timestamp was sent, then we add it to the directives */
    if (0 < timestamp) {
        cd->ndirs++;
    }
    PMIX_INFO_CREATE(cd->directives, cd->ndirs);
    if (NULL == cd->directives) {
        rc = PMIX_ERR_NOMEM;
        goto exit;
    }
    /* the caddy owns this array and must release it when done - set
     * before the unpack below so an early return cannot strand it */
    cd->dircopy = true;

    /* unpack the directives */
    if (0 < cnt) {
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->directives, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    /* the source and timestamp are ours to give: drop any the requester
     * included, and close up the array behind them. So is the process the
     * message is logged for, unless the request comes from a peer that
     * may relay others' - then the first proc it names is kept */
    m = 0;
    for (n = 0; n < (size_t) cnt; n++) {
        if (PMIX_CHECK_KEY(&cd->directives[n], PMIX_REQUESTOR) && !have_requestor &&
            pmix_server_peer_may_relay(peer) && PMIX_PROC == cd->directives[n].value.type &&
            NULL != cd->directives[n].value.data.proc) {
            have_requestor = true;
        } else if (PMIX_CHECK_KEY(&cd->directives[n], PMIX_LOG_SOURCE) ||
                   PMIX_CHECK_KEY(&cd->directives[n], PMIX_LOG_TIMESTAMP) ||
                   PMIX_CHECK_KEY(&cd->directives[n], PMIX_REQUESTOR)) {
            PMIX_INFO_DESTRUCT(&cd->directives[n]);
            continue;
        }
        if (m != n) {
            memcpy(&cd->directives[m], &cd->directives[n], sizeof(pmix_info_t));
            PMIX_INFO_CONSTRUCT(&cd->directives[n]);
        }
        ++m;
    }
    PMIX_INFO_LOAD(&cd->directives[m], PMIX_LOG_SOURCE, &proc, PMIX_PROC);
    cd->ndirs = m + 1;
    if (0 < timestamp) {
        PMIX_INFO_LOAD(&cd->directives[m + 1], PMIX_LOG_TIMESTAMP, &timestamp, PMIX_TIME);
        cd->ndirs = m + 2;
    }
    /* PMIX_NSPACE in a log request names the job whose duplicate
     * suppression the message falls under. A request from a client or
     * tool falls under that requester's own namespace, so set it to that
     * here - before plog or the host sees the request */
    for (n = 0; n < m; n++) {
        if (PMIX_CHECK_KEY(&cd->directives[n], PMIX_NSPACE)) {
            PMIX_VALUE_DESTRUCT(&cd->directives[n].value);
            PMIX_VALUE_LOAD(&cd->directives[n].value, proc.nspace, PMIX_STRING);
        }
    }

    /* if we are not the gateway, or the host-only log param is set,
     * then pass this up to the host for transfer to the gateway, if
     * available */
    if (!PMIX_PEER_IS_GATEWAY(pmix_globals.mypeer) || pmix_log_host_only) {
        pmix_output_verbose(2, pmix_plog_base_framework.framework_output,
                            "pmix:server not gateway");
        cd->cbfunc.opcbfn = cbfunc;
        cd->cbdata = cbdata;
        /* pass the requester's identity to the host */
        rc = pmix_server_add_requester_id(peer, &cd->directives, &cd->ndirs);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
        if (NULL != pmix_host_server.log2) {
            pmix_output_verbose(2, pmix_plog_base_framework.framework_output,
                                "pmix:server using log2 upcall");
            PMIX_HOST_UPCALL(rc, op, log2, localcbfn, cd, &proc, cd->info, cd->ninfo,
                             cd->directives, cd->ndirs);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(cd);
                return rc;
            }

        } else if (NULL != pmix_host_server.log) {
            pmix_output_verbose(2, pmix_plog_base_framework.framework_output,
                                "pmix:server using log upcall");
            hostreq = pmix_host_request_op(localcbfn, cd);
            if (NULL == hostreq) {
                PMIX_RELEASE(cd);
                return PMIX_ERR_NOMEM;
            }
            pmix_host_server.log(&proc, cd->info, cd->ninfo,
                                 cd->directives, cd->ndirs,
                                 pmix_host_answer_op, hostreq);
        } else {
            // tell the client that we cannot do this
            PMIX_RELEASE(cd);
            return PMIX_ERR_NOT_AVAILABLE;
        }
        return PMIX_SUCCESS;
    }

    /* pass it down, saying whose it is: the host is told that by the
     * up-call, and a logging component by this */
    pmix_output_verbose(2, pmix_plog_base_framework.framework_output,
                        "pmix:server processing locally");
    if (!have_requestor) {
        PMIX_INFO_LOAD(&cd->directives[cd->ndirs], PMIX_REQUESTOR, &proc, PMIX_PROC);
        ++cd->ndirs;
    }
    rc = pmix_plog.log(&proc, cd->info, cd->ninfo, cd->directives, cd->ndirs);
    if (PMIX_SUCCESS == rc) {
        // mark that it was done atomically
        rc = PMIX_OPERATION_SUCCEEDED;
    }

exit:
    PMIX_RELEASE(cd);
    return rc;
}

pmix_status_t pmix_server_alloc(pmix_peer_t *peer, pmix_buffer_t *buf,
                                pmix_info_cbfunc_t cbfunc,
                                void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_query_caddy_t *cd;
    pmix_proc_t proc;
    pmix_alloc_directive_t directive;

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "%s recvd allocate request from client %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_PEER_PRINT(peer));

    if (NULL == pmix_host_server.allocate) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_query_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbdata = cbdata;

    /* unpack the directive */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &directive, &cnt, PMIX_ALLOC_DIRECTIVE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack the number of info objects */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the info */
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* pass the requester's identity to the host */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, info, allocate, cbfunc, cd, &proc, directive, cd->info, cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        goto exit;
    }
    return PMIX_SUCCESS;

exit:
    PMIX_RELEASE(cd);
    return rc;
}

/* One target epilog, plus what this request would add to it. The three
 * staging lists are what make a job-control request atomic: nothing is
 * put on an epilog until the whole request is known to be acceptable,
 * because those lists outlive the request and the client that is told
 * the request failed has no way to take anything back off them. */
typedef struct {
    pmix_list_item_t super;
    pmix_epilog_t *epi;
    pmix_list_t newignores;
    pmix_list_t newdirs;
    pmix_list_t newfiles;
    /* What is on those lists and the epilog's own, by path. An entry is
     * removed as the peer that asked for it, so another peer's entry for
     * the same path is a different entry - it must neither stand in for
     * this one nor be widened by it - and only the requester's own
     * directories and files are here. */
    pmix_hash_table_t ignores;
    pmix_hash_table_t dirs;    /* on the epilog */
    pmix_hash_table_t adding;  /* directories of this request */
    pmix_hash_table_t files;
} pmix_srvr_epi_caddy_t;
static void epicon(pmix_srvr_epi_caddy_t *p)
{
    p->epi = NULL;
    PMIX_CONSTRUCT(&p->newignores, pmix_list_t);
    PMIX_CONSTRUCT(&p->newdirs, pmix_list_t);
    PMIX_CONSTRUCT(&p->newfiles, pmix_list_t);
    PMIX_CONSTRUCT(&p->ignores, pmix_hash_table_t);
    PMIX_CONSTRUCT(&p->dirs, pmix_hash_table_t);
    PMIX_CONSTRUCT(&p->adding, pmix_hash_table_t);
    PMIX_CONSTRUCT(&p->files, pmix_hash_table_t);
}
static void epides(pmix_srvr_epi_caddy_t *p)
{
    /* on the way out of an accepted request these are empty, the entries
     * having been joined onto the epilog's own lists; on a refused one
     * they still hold everything the request would have applied */
    PMIX_LIST_DESTRUCT(&p->newignores);
    PMIX_LIST_DESTRUCT(&p->newdirs);
    PMIX_LIST_DESTRUCT(&p->newfiles);
    PMIX_DESTRUCT(&p->ignores);
    PMIX_DESTRUCT(&p->dirs);
    PMIX_DESTRUCT(&p->adding);
    PMIX_DESTRUCT(&p->files);
}
static PMIX_CLASS_INSTANCE(pmix_srvr_epi_caddy_t, pmix_list_item_t, epicon, epides);

/* A directory already registered on a target epilog whose flags this
 * request would widen, per the RFC precedence rule. Staged rather than
 * applied in place for the same reason as the lists above - and with
 * more reason, since turning a non-recursive entry recursive is the most
 * destructive thing this handler can do. */
typedef struct {
    pmix_list_item_t super;
    pmix_cleanup_dir_t *dir;
} pmix_srvr_epi_upgrade_t;
static PMIX_CLASS_INSTANCE(pmix_srvr_epi_upgrade_t, pmix_list_item_t, NULL, NULL);

/* A path is looked up by its hash from a seed of our own, and not as a
 * string: how evenly those spread depends on the strings alone */
static uint64_t path_key(const char *path)
{
    static uint64_t seed = 0;

    if (0 == seed) {
        seed = ((uint64_t) pmix_util_hash_seed(&seed) << 32) | pmix_util_hash_seed(path) | 1;
    }
    return pmix_util_hash_string(seed, path);
}

static void *path_find(pmix_hash_table_t *ht, const char *path)
{
    void *val = NULL;

    if (PMIX_SUCCESS != pmix_hash_table_get_value_uint64(ht, path_key(path), &val)) {
        return NULL;
    }
    return val;
}

static pmix_status_t path_add(pmix_hash_table_t *ht, const char *path, void *entry)
{
    return pmix_hash_table_set_value_uint64(ht, path_key(path), entry);
}

/* fill in the paths the epilog has already */
static pmix_status_t epi_index(pmix_srvr_epi_caddy_t *epicd, uid_t uid, gid_t gid)
{
    pmix_cleanup_file_t *cf;
    pmix_cleanup_dir_t *cd;
    pmix_status_t rc = PMIX_SUCCESS;

    pmix_hash_table_init(&epicd->ignores, pmix_list_get_size(&epicd->epi->ignores) + 16);
    pmix_hash_table_init(&epicd->dirs, pmix_list_get_size(&epicd->epi->cleanup_dirs) + 16);
    pmix_hash_table_init(&epicd->adding, 16);
    pmix_hash_table_init(&epicd->files, pmix_list_get_size(&epicd->epi->cleanup_files) + 16);

    PMIX_LIST_FOREACH (cf, &epicd->epi->ignores, pmix_cleanup_file_t) {
        rc = path_add(&epicd->ignores, cf->path, cf);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    PMIX_LIST_FOREACH (cd, &epicd->epi->cleanup_dirs, pmix_cleanup_dir_t) {
        if (uid == cd->uid && gid == cd->gid) {
            rc = path_add(&epicd->dirs, cd->path, cd);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
    }
    PMIX_LIST_FOREACH (cf, &epicd->epi->cleanup_files, pmix_cleanup_file_t) {
        if (uid == cf->uid && gid == cf->gid) {
            rc = path_add(&epicd->files, cf->path, cf);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
    }
    return PMIX_SUCCESS;
}

/* Build a cleanup-file entry carrying its own copy of the path, which is
 * the first "len" characters. An entry with a NULL path must never reach a
 * list - which is why the failure to copy it takes the entry with it. */
static pmix_cleanup_file_t *epi_new_file(const char *path, size_t len)
{
    pmix_cleanup_file_t *cf;

    cf = PMIX_NEW(pmix_cleanup_file_t);
    if (NULL == cf) {
        return NULL;
    }
    cf->path = strndup(path, len);
    if (NULL == cf->path) {
        PMIX_RELEASE(cf);
        return NULL;
    }
    return cf;
}

static pmix_cleanup_dir_t *epi_new_dir(const char *path, size_t len)
{
    pmix_cleanup_dir_t *cdir;

    cdir = PMIX_NEW(pmix_cleanup_dir_t);
    if (NULL == cdir) {
        return NULL;
    }
    cdir->path = strndup(path, len);
    if (NULL == cdir->path) {
        PMIX_RELEASE(cdir);
        return NULL;
    }
    return cdir;
}

/* Count an entry for the process asking for it, unless it has as many as
 * it may. The entry's destructor takes it off the count, so one that is
 * staged and never committed leaves nothing behind. "under_way" is what
 * pmix_epilog_under_way() has for the process's user: paths that have left
 * a process's count and still have to be removed. "bytes_under_way" is the
 * memory they take */
static pmix_status_t epi_count(pmix_rank_info_t *info, size_t under_way,
                               size_t bytes_under_way, const char *path,
                               struct pmix_rank_info_t **holder)
{
    const size_t len = strlen(path) + 1;

    if (pmix_server_at_limit(info->ncleanups + under_way) ||
        pmix_server_at_byte_limit(info->nbytes + bytes_under_way, len)) {
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    PMIX_RETAIN(info);
    *holder = info;
    ++info->ncleanups;
    info->nbytes += len;
    return PMIX_SUCCESS;
}

/* Expand a comma-delimited path list into one entry per path.
 * PMIX_REGISTER_CLEANUP, PMIX_REGISTER_CLEANUP_DIR and
 * PMIX_CLEANUP_IGNORE are all documented as comma-delimited lists, and
 * the expansion used to happen only in pmix_execute_epilog - so every
 * comparison in between was made against the unexpanded string, and
 * three separate things silently stopped working for a list of more
 * than one path. dirpath_destroy strcmp's an ignore against a filename
 * it has just constructed, so an ignore of "/a,/b" protected neither;
 * it decides PMIX_CLEANUP_LEAVE_TOPDIR by comparing the directory it is
 * descending against cd->path, which a list never equals, so the flag
 * was dropped; and neither the duplicate scan nor the conflict scan
 * here could see the paths inside one. Expanding at registration makes
 * every one of those a whole-path comparison, and leaves the epilog
 * nothing left to split. */
static pmix_status_t epi_cache_paths(pmix_list_t *list, const char *paths, bool dirs)
{
    pmix_cleanup_file_t *cf;
    pmix_cleanup_dir_t *cdir;
    size_t len;
    bool any = false;

    for (; '\0' != *paths; paths += len) {
        if (',' == *paths) {
            len = 1;
            continue;
        }
        len = strcspn(paths, ",");
        any = true;
        if (pmix_server_at_limit(pmix_list_get_size(list))) {
            return PMIX_ERR_OUT_OF_RESOURCE;
        }
        if (dirs) {
            cdir = epi_new_dir(paths, len);
            if (NULL == cdir) {
                return PMIX_ERR_NOMEM;
            }
            pmix_list_append(list, &cdir->super);
        } else {
            cf = epi_new_file(paths, len);
            if (NULL == cf) {
                return PMIX_ERR_NOMEM;
            }
            pmix_list_append(list, &cf->super);
        }
    }
    /* a value that is nothing but delimiters names no path at all */
    return any ? PMIX_SUCCESS : PMIX_ERR_BAD_PARAM;
}

/* The first of these sorted procs that is not before this namespace */
static size_t first_of_nspace(const pmix_proc_t *procs, size_t nprocs, const char *nspace)
{
    size_t lo = 0, hi = nprocs, mid;

    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (0 > strncmp(procs[mid].nspace, nspace, PMIX_MAX_NSLEN)) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool names_nspace(const pmix_proc_t *procs, size_t nprocs, const char *nspace)
{
    const size_t n = first_of_nspace(procs, nprocs, nspace);

    return (n < nprocs && 0 == strncmp(procs[n].nspace, nspace, PMIX_MAX_NSLEN));
}

static pmix_status_t add_epilog(pmix_list_t *epicache, pmix_epilog_t *epi)
{
    pmix_srvr_epi_caddy_t *epicd = PMIX_NEW(pmix_srvr_epi_caddy_t);

    if (NULL == epicd) {
        return PMIX_ERR_NOMEM;
    }
    epicd->epi = epi;
    pmix_list_append(epicache, &epicd->super);
    return PMIX_SUCCESS;
}

/* Find the epilogs of a request's targets, each once however often it is
 * named: a job's own for a wildcard rank, else that of the local client.
 * "procs" is sorted, and its repeats are taken out. Sets "unknown" if a
 * target is of a job we do not know. */
static pmix_status_t find_epilogs(pmix_proc_t *procs, size_t *nprocs, pmix_list_t *epicache,
                                  bool *unknown)
{
    pmix_namespace_t *nptr;
    pmix_peer_t *pr;
    pmix_proc_t key, *hit;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n, m, nknown = 0;
    bool *done;
    int i;

    qsort(procs, *nprocs, sizeof(pmix_proc_t), pmix_util_compare_proc);
    for (n = 0, m = 0; n < *nprocs; n++) {
        /* a target must name a valid namespace */
        if (PMIx_Nspace_invalid(procs[n].nspace)) {
            return PMIX_ERR_BAD_PARAM;
        }
        if (0 == m || 0 != pmix_util_compare_proc(&procs[m - 1], &procs[n])) {
            if (m != n) {
                memcpy(&procs[m], &procs[n], sizeof(pmix_proc_t));
            }
            ++m;
        }
    }
    *nprocs = m;

    PMIX_LIST_FOREACH (nptr, &pmix_globals.nspaces, pmix_namespace_t) {
        n = first_of_nspace(procs, m, nptr->nspace);
        for (; n < m && 0 == strncmp(procs[n].nspace, nptr->nspace, PMIX_MAX_NSLEN); n++) {
            ++nknown;
            if (PMIX_RANK_WILDCARD == procs[n].rank) {
                rc = add_epilog(epicache, &nptr->epilog);
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
            }
        }
    }
    /* a job we do not know has no epilog to put cleanup on, and a peer
     * naming one must not make us invent it - that left a namespace on our
     * list for the life of the server, with no owner, for anyone to fill.
     * The host may still know the target, so the request goes on to it;
     * cleanup aimed there is refused later */
    *unknown = (nknown < m);

    done = (bool *) calloc(m, sizeof(bool));
    if (NULL == done) {
        return PMIX_ERR_NOMEM;
    }
    /* we can only do cleanup for a local client */
    for (i = 0; i < pmix_server_globals.clients.size; i++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, i);
        if (NULL == pr || PMIX_RANK_WILDCARD == pr->info->pname.rank) {
            continue;
        }
        PMIX_LOAD_PROCID(&key, pr->info->pname.nspace, pr->info->pname.rank);
        hit = (pmix_proc_t *) bsearch(&key, procs, m, sizeof(pmix_proc_t),
                                      pmix_util_compare_proc);
        if (NULL == hit || done[hit - procs]) {
            continue;
        }
        done[hit - procs] = true;
        rc = add_epilog(epicache, &pr->epilog);
        if (PMIX_SUCCESS != rc) {
            break;
        }
    }
    free(done);
    return rc;
}

pmix_status_t pmix_server_job_ctrl(pmix_peer_t *peer, pmix_buffer_t *buf,
                                   pmix_info_cbfunc_t cbfunc,
                                   void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_query_caddy_t *cd;
    pmix_namespace_t *nptr;
    pmix_proc_t proc, *targets = NULL;
    size_t n, nid = 0, ntargets = 0, under_way, bytes_under_way;
    bool recurse = false, empty = false, leave_topdir = false;
    pmix_list_t cachedirs, cachefiles, ignorefiles, epicache, upgrades;
    pmix_srvr_epi_caddy_t *epicd = NULL;
    pmix_srvr_epi_upgrade_t *upg;
    pmix_cleanup_file_t *cf, *cfptr;
    pmix_cleanup_dir_t *cdir, *cdir2, *cdirptr;
    bool unknown_target = false;
    uid_t uid;
    gid_t gid;

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "recvd job control request from client");

    if (NULL == pmix_host_server.job_control) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_query_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbdata = cbdata;

    /* construct every local list up front so that a single cleanup at the
     * exit label covers all of them - the bad-param and no-memory paths in
     * the directive scan below used to jump past their destructors and
     * leak whatever cleanup entries had already been cached. Every list is
     * destructed exactly once, on the way out: PMIX_LIST_DESTRUCT ends in
     * PMIX_DESTRUCT, which zeroes the object's magic id, so a second one
     * on the same list trips the magic-id assertion in a --enable-debug
     * build. Do not re-add the mid-function destructs. */
    PMIX_CONSTRUCT(&epicache, pmix_list_t);
    PMIX_CONSTRUCT(&cachedirs, pmix_list_t);
    PMIX_CONSTRUCT(&cachefiles, pmix_list_t);
    PMIX_CONSTRUCT(&ignorefiles, pmix_list_t);
    PMIX_CONSTRUCT(&upgrades, pmix_list_t);

    /* unpack the number of targets */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ntargets, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = cd->ntargets;
    if (!pmix_bfrop_count_fits(buf, cd->ntargets, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    if (0 < cd->ntargets) {
        PMIX_PROC_CREATE(cd->targets, cd->ntargets);
        cnt = cd->ntargets;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->targets, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* check targets to find proper place to put any epilog requests */
    if (NULL == cd->targets) {
        rc = add_epilog(&epicache, &peer->nptr->epilog);
        if (PMIX_SUCCESS != rc) {
            goto exit;
        }
    } else {
        /* the host gets the targets as they were given */
        ntargets = cd->ntargets;
        PMIX_PROC_CREATE(targets, ntargets);
        if (NULL == targets) {
            rc = PMIX_ERR_NOMEM;
            goto exit;
        }
        memcpy(targets, cd->targets, ntargets * sizeof(pmix_proc_t));
        rc = find_epilogs(targets, &ntargets, &epicache, &unknown_target);
        if (PMIX_SUCCESS != rc) {
            goto exit;
        }
    }

    /* unpack the number of info objects */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the info */
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    /* pass the requester's identity to the host. Added before the
     * cleanup directives are staged, since nothing may fail once they
     * are committed - and so the entries it adds are counted below */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* if this includes a request for post-termination cleanup, we handle
     * that request ourselves */
    cnt = 0; // track how many infos are cleanup related
    for (n = 0; n < cd->ninfo; n++) {
        if (PMIX_CHECK_KEY(&cd->info[n], PMIX_REGISTER_CLEANUP)) {
            ++cnt;
            if (PMIX_STRING != cd->info[n].value.type || NULL == cd->info[n].value.data.string) {
                /* return an error */
                rc = PMIX_ERR_BAD_PARAM;
                goto exit;
            }
            rc = epi_cache_paths(&cachefiles, cd->info[n].value.data.string, false);
            if (PMIX_SUCCESS != rc) {
                /* return an error */
                goto exit;
            }
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_REGISTER_CLEANUP_DIR)) {
            ++cnt;
            if (PMIX_STRING != cd->info[n].value.type || NULL == cd->info[n].value.data.string) {
                /* return an error */
                rc = PMIX_ERR_BAD_PARAM;
                goto exit;
            }
            rc = epi_cache_paths(&cachedirs, cd->info[n].value.data.string, true);
            if (PMIX_SUCCESS != rc) {
                /* return an error */
                goto exit;
            }
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_CLEANUP_RECURSIVE)) {
            recurse = PMIX_INFO_TRUE(&cd->info[n]);
            ++cnt;
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_CLEANUP_EMPTY)) {
            /* counted like the rest of the family: the count is what
             * decides whether this is a request we answer ourselves, and
             * leaving this key out of it sent a request carrying nothing
             * but cleanup directives up to the host as well, to be
             * registered a second time */
            empty = PMIX_INFO_TRUE(&cd->info[n]);
            ++cnt;
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_CLEANUP_IGNORE)) {
            if (PMIX_STRING != cd->info[n].value.type || NULL == cd->info[n].value.data.string) {
                /* return an error */
                rc = PMIX_ERR_BAD_PARAM;
                goto exit;
            }
            rc = epi_cache_paths(&ignorefiles, cd->info[n].value.data.string, false);
            if (PMIX_SUCCESS != rc) {
                /* return an error */
                goto exit;
            }
            ++cnt;
        } else if (PMIX_CHECK_KEY(&cd->info[n], PMIX_CLEANUP_LEAVE_TOPDIR)) {
            leave_topdir = PMIX_INFO_TRUE(&cd->info[n]);
            ++cnt;
        } else if (pmix_server_is_stamped_key(cd->info[n].key)) {
            /* the requester's identity, as stamped above - two to four
             * entries, depending on the transport and on whether a
             * group was requested */
            ++nid;
        }
    }
    if (0 < cnt) {
        /* Cleanup is removed as the peer that asked for it (each entry
         * records who), and is put only on the epilogs of jobs that peer
         * is allowed to act on - see docs/hosts/access-control.rst. With no
         * targets the cleanup is on the requester's own job */
        if (unknown_target) {
            rc = PMIX_ERR_NOT_FOUND;
            goto exit;
        }
        uid = peer->info->uid;
        gid = peer->info->gid;
        if (NULL != targets) {
            PMIX_LIST_FOREACH (nptr, &pmix_globals.nspaces, pmix_namespace_t) {
                if (names_nspace(targets, ntargets, nptr->nspace) &&
                    !pmix_server_peer_permitted(peer, nptr)) {
                    rc = PMIX_ERR_NO_PERMISSIONS;
                    goto exit;
                }
            }
        }
        /* Stage the whole request against every target epilog before any
         * of it is applied. The lists we would be appending to live as
         * long as the namespace or the peer, so anything put on one
         * outlives the request - and a request refused with
         * PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES used to leave its
         * ignores, the directories accepted ahead of the conflicting one,
         * and any flag widening it had applied to already-registered
         * entries sitting there with the client told the whole thing had
         * failed. Widening is the sharpest of those: an entry the client
         * believes untouched becomes recursive, and deletes a subtree at
         * termination. The allocation arms had the same shape. So: build
         * everything first, and commit only once nothing can fail. */

        /* PMIX_CLEANUP_RECURSIVE and PMIX_CLEANUP_EMPTY are mutually
         * exclusive: the first removes every file and then the
         * directories that held them, the second removes only the
         * directories that are already empty and leaves every file
         * alone. A request asking for both has not said what it wants,
         * and guessing either way destroys or spares data the client did
         * not ask us to destroy or spare */
        under_way = pmix_epilog_under_way(uid);
        bytes_under_way = pmix_epilog_bytes_under_way(uid);
        if (recurse && empty) {
            rc = PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES;
            goto exit;
        }

        PMIX_LIST_FOREACH (epicd, &epicache, pmix_srvr_epi_caddy_t) {
            rc = epi_index(epicd, uid, gid);
            if (PMIX_SUCCESS != rc) {
                goto exit;
            }
        }

        /* the ignores, which are what the two loops below conflict
         * against - a directive naming a path this request is also asking
         * to clean must be refused whichever order the info array put
         * them in, exactly as before */
        PMIX_LIST_FOREACH (cf, &ignorefiles, pmix_cleanup_file_t) {
            PMIX_LIST_FOREACH (epicd, &epicache, pmix_srvr_epi_caddy_t) {
                /* scan the list we are about to append to. This loop was
                 * cloned from the cleanup_files one below and kept its
                 * scan list, so it asked whether the path was already
                 * registered for *cleanup* and then appended to "ignores"
                 * regardless of the answer. Both halves of that were
                 * wrong: a repeat of the same ignore directive was never
                 * recognized as a duplicate, so every job-control request
                 * carrying one appended another copy to a list that is
                 * walked once per file by dirpath_destroy; and an ignore
                 * naming a path already registered for cleanup was
                 * silently dropped, so the epilog deleted a file the
                 * client had asked it to leave alone */
                if (NULL != path_find(&epicd->ignores, cf->path)) {
                    continue;
                }
                /* stage a copy - cf itself is a member of the local
                 * ignorefiles list (destructed below), so staging
                 * &cf->super would put one item on two lists and leave a
                 * dangling entry when ignorefiles is freed */
                cfptr = epi_new_file(cf->path, strlen(cf->path));
                if (NULL == cfptr) {
                    rc = PMIX_ERR_NOMEM;
                    goto exit;
                }
                pmix_list_append(&epicd->newignores, &cfptr->super);
                rc = epi_count(peer->info, under_way, bytes_under_way, cfptr->path,
                               &cfptr->holder);
                if (PMIX_SUCCESS != rc) {
                    goto exit;
                }
                rc = path_add(&epicd->ignores, cfptr->path, cfptr);
                if (PMIX_SUCCESS != rc) {
                    goto exit;
                }
            }
        }
        /* now look at the directories */
        PMIX_LIST_FOREACH (cdir, &cachedirs, pmix_cleanup_dir_t) {
            PMIX_LIST_FOREACH (epicd, &epicache, pmix_srvr_epi_caddy_t) {
                /* scan the existing list of directories for any duplicate
                 * registered by the same peer identity */
                cdir2 = (pmix_cleanup_dir_t *) path_find(&epicd->dirs, cdir->path);
                if (NULL != cdir2) {
                    /* duplicate - check for difference in flags per RFC
                     * precedence rules. The entry that has to absorb the
                     * more permissive flag is the one already registered
                     * on the epilog (cdir2); cdir is the request-local
                     * copy we are about to discard, and its flags are
                     * never read, so upgrading it did nothing at all.
                     * Note that a duplicate is never conflict-checked,
                     * here or before this change: the path is already
                     * registered for cleanup, so the question of whether
                     * it may be has been answered */
                    if ((!cdir2->recurse && recurse) ||
                        (!cdir2->empty && empty && !cdir2->recurse) ||
                        (!cdir2->leave_topdir && leave_topdir)) {
                        upg = PMIX_NEW(pmix_srvr_epi_upgrade_t);
                        if (NULL == upg) {
                            rc = PMIX_ERR_NOMEM;
                            goto exit;
                        }
                        upg->dir = cdir2;
                        pmix_list_append(&upgrades, &upg->super);
                    }
                    continue;
                }
                if (NULL != path_find(&epicd->adding, cdir->path)) {
                    /* an earlier copy in this same request already staged
                     * it, and every entry this request stages carries the
                     * request's own flags, so there is nothing to widen */
                    continue;
                }
                /* check for conflict with an ignore - one already
                 * registered, or one this request is adding */
                if (NULL != path_find(&epicd->ignores, cdir->path)) {
                    /* return an error */
                    rc = PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES;
                    goto exit;
                }
                cdirptr = epi_new_dir(cdir->path, strlen(cdir->path));
                if (NULL == cdirptr) {
                    rc = PMIX_ERR_NOMEM;
                    goto exit;
                }
                cdirptr->recurse = recurse;
                cdirptr->empty = empty;
                cdirptr->leave_topdir = leave_topdir;
                cdirptr->uid = uid;
                cdirptr->gid = gid;
                pmix_list_append(&epicd->newdirs, &cdirptr->super);
                rc = epi_count(peer->info, under_way, bytes_under_way, cdirptr->path,
                               &cdirptr->holder);
                if (PMIX_SUCCESS != rc) {
                    goto exit;
                }
                rc = path_add(&epicd->adding, cdirptr->path, cdirptr);
                if (PMIX_SUCCESS != rc) {
                    goto exit;
                }
            }
        }
        PMIX_LIST_FOREACH (cf, &cachefiles, pmix_cleanup_file_t) {
            PMIX_LIST_FOREACH (epicd, &epicache, pmix_srvr_epi_caddy_t) {
                /* scan the existing list of files for any duplicate
                 * registered by the same peer identity */
                if (NULL != path_find(&epicd->files, cf->path)) {
                    continue;
                }
                /* check for conflict with an ignore */
                if (NULL != path_find(&epicd->ignores, cf->path)) {
                    /* return an error */
                    rc = PMIX_ERR_CONFLICTING_CLEANUP_DIRECTIVES;
                    goto exit;
                }
                cfptr = epi_new_file(cf->path, strlen(cf->path));
                if (NULL == cfptr) {
                    rc = PMIX_ERR_NOMEM;
                    goto exit;
                }
                cfptr->uid = uid;
                cfptr->gid = gid;
                pmix_list_append(&epicd->newfiles, &cfptr->super);
                rc = epi_count(peer->info, under_way, bytes_under_way, cfptr->path,
                               &cfptr->holder);
                if (PMIX_SUCCESS != rc) {
                    goto exit;
                }
                rc = path_add(&epicd->files, cfptr->path, cfptr);
                if (PMIX_SUCCESS != rc) {
                    goto exit;
                }
            }
        }

        /* the request is acceptable in full - commit it. Nothing below
         * here allocates or can fail, which is what makes the whole
         * request either applied or not applied */
        PMIX_LIST_FOREACH (upg, &upgrades, pmix_srvr_epi_upgrade_t) {
            if (recurse) {
                /* the two modes cannot both be set on an entry, and
                 * recursive is the more permissive of them - it removes
                 * everything the empty mode would have and the files as
                 * well - so it is the one the precedence rule keeps */
                upg->dir->recurse = true;
                upg->dir->empty = false;
            }
            if (empty && !upg->dir->recurse) {
                upg->dir->empty = true;
            }
            if (leave_topdir) {
                upg->dir->leave_topdir = true;
            }
        }
        PMIX_LIST_FOREACH (epicd, &epicache, pmix_srvr_epi_caddy_t) {
            pmix_list_join(&epicd->epi->ignores,
                           pmix_list_get_end(&epicd->epi->ignores),
                           &epicd->newignores);
            pmix_list_join(&epicd->epi->cleanup_dirs,
                           pmix_list_get_end(&epicd->epi->cleanup_dirs),
                           &epicd->newdirs);
            pmix_list_join(&epicd->epi->cleanup_files,
                           pmix_list_get_end(&epicd->epi->cleanup_files),
                           &epicd->newfiles);
        }
        if ((size_t) cnt + nid == cd->ninfo) {
            /* nothing but cleanup directives and the requester's
             * identity - nothing more to do */
            rc = PMIX_OPERATION_SUCCEEDED;
            goto exit;
        }
    }

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, info, job_control, cbfunc, cd, &proc, cd->targets, cd->ntargets,
                     cd->info, cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        goto exit;
    }
    PMIX_LIST_DESTRUCT(&epicache);
    PMIX_LIST_DESTRUCT(&cachedirs);
    PMIX_LIST_DESTRUCT(&cachefiles);
    PMIX_LIST_DESTRUCT(&ignorefiles);
    PMIX_LIST_DESTRUCT(&upgrades);
    free(targets);
    return PMIX_SUCCESS;

exit:
    PMIX_RELEASE(cd);
    free(targets);
    PMIX_LIST_DESTRUCT(&epicache);
    PMIX_LIST_DESTRUCT(&cachedirs);
    PMIX_LIST_DESTRUCT(&cachefiles);
    PMIX_LIST_DESTRUCT(&ignorefiles);
    PMIX_LIST_DESTRUCT(&upgrades);
    return rc;
}

/* The event a client's monitor may raise: PMIX_SUCCESS (the monitor's
 * own code), one of the monitor codes, or a code of the user's - one
 * beyond PMIX_EXTERNAL_ERR_BASE or a positive one, which PMIx never
 * defines. Any other code is refused */
static bool monitor_code_permitted(pmix_status_t code)
{
    switch (code) {
    case PMIX_SUCCESS:
    case PMIX_MONITOR_HEARTBEAT_ALERT:
    case PMIX_MONITOR_FILE_ALERT:
    case PMIX_MONITOR_RESUSAGE_UPDATE:
        return true;
    default:
        return 0 < code || PMIX_EXTERNAL_ERR_BASE >= code;
    }
}

pmix_status_t pmix_server_monitor(pmix_peer_t *peer, pmix_buffer_t *buf,
                                  pmix_info_cbfunc_t cbfunc,
                                  void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_cb_t *cb;
    size_t nbytes;

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "recvd monitor request from client %s",
                        PMIX_PEER_PRINT(peer));

    cb = PMIX_NEW(pmix_cb_t);
    if (NULL == cb) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_PROC_CREATE(cb->proc, 1);
    if (NULL == cb->proc) {
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOMEM;
    }
    PMIX_LOAD_PROCID(&cb->proc[0], peer->info->pname.nspace, peer->info->pname.rank);
    cb->nprocs = 1;
    cb->cbdata = cbdata;
    cb->cbfunc.infofn = cbfunc;

    /* unpack what is to be monitored */
    cb->info = PMIx_Info_create(1);
    if (NULL == cb->info) {
        PMIX_RELEASE(cb);
        return PMIX_ERR_NOMEM;
    }
    /* the count is what lets the caddy free the array - PMIx_Info_free
     * releases nothing when told there are no elements */
    cb->ninfo = 1;
    cb->infocopy = true;
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, cb->info, &cnt, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack the error code */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cb->status, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    if (!monitor_code_permitted(cb->status)) {
        pmix_output_verbose(2, pmix_server_globals.base_output,
                            "monitor request from %s refused - it may not raise %s",
                            PMIX_PEER_PRINT(peer), PMIx_Error_string(cb->status));
        rc = PMIX_ERR_BAD_PARAM;
        goto exit;
    }

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cb->ndirs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = cb->ndirs;
    if (!pmix_bfrop_count_fits(buf, cb->ndirs, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the directives */
    if (0 < cb->ndirs) {
        PMIX_INFO_CREATE(cb->directives, cb->ndirs);
        /* we unpacked these ourselves, so the caddy owns them - the
         * common monitor code borrows its directives from the caller
         * and so cannot free them on our behalf */
        cb->dircopy = true;
        cnt = cb->ndirs;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cb->directives, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    /* pass the requester's identity to the host - the array this makes
     * is ours as well, even when no directives were sent */
    rc = pmix_server_add_requester_id(peer, &cb->directives, &cb->ndirs);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    cb->dircopy = true;

    /* it may have to wait for its turn */
    nbytes = pmix_server_info_bytes(cb->info, cb->ninfo) +
             pmix_server_info_bytes(cb->directives, cb->ndirs);
    if (pmix_server_at_byte_limit(peer->info->nbytes, nbytes)) {
        rc = PMIX_ERR_OUT_OF_RESOURCE;
        goto exit;
    }
    PMIX_RETAIN(peer->info);
    cb->held.info = peer->info;
    cb->held.nbytes = nbytes;
    peer->info->nbytes += nbytes;

    // pass this over to be processed
    PMIX_THREADSHIFT(cb, pmix_monitor_processing);
    return PMIX_SUCCESS;

exit:
    /* the pmix_cb_t destructor does not free the proc array - only the
     * completion path through pmix_monitor_processing does, and we are
     * not going to reach it */
    PMIX_PROC_FREE(cb->proc, 1);
    PMIX_RELEASE(cb);
    return rc;
}

pmix_status_t pmix_server_get_credential(pmix_peer_t *peer, pmix_buffer_t *buf,
                                         pmix_credential_cbfunc_t cbfunc, void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_query_caddy_t *cd;
    pmix_proc_t proc;

    pmix_output_verbose(2, pmix_globals.debug_output, "recvd get credential request from client");

    if (NULL == pmix_host_server.get_credential) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_query_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbdata = cbdata;

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the directives */
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* pass the requester's identity to the host */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, cred, get_credential, cbfunc, cd, &proc, cd->info, cd->ninfo);
    /* PMIX_OPERATION_SUCCEEDED cannot express this operation's result -
     * the credential itself, which comes back through the callback the
     * switchyard always supplies, since pmix_credential_cbfunc_t carries
     * no other channel. Left alone it falls into the error arm below and
     * reaches the client as a synthesized status-only reply, which that
     * client reads as a success carrying no credential */
    if (PMIX_UNLIKELY(PMIX_OPERATION_SUCCEEDED == rc)) {
        pmix_show_help("help-pmix-server.txt", "atomic-completion-unsupported",
                       true, "PMIx_Get_credential");
        rc = PMIX_ERR_NOT_SUPPORTED;
    }
    if (PMIX_SUCCESS != rc) {
        goto exit;
    }
    return PMIX_SUCCESS;

exit:
    PMIX_RELEASE(cd);
    return rc;
}

pmix_status_t pmix_server_validate_credential(pmix_peer_t *peer, pmix_buffer_t *buf,
                                              pmix_validation_cbfunc_t cbfunc, void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_query_caddy_t *cd;
    pmix_proc_t proc;

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "recvd validate credential request from client");

    if (NULL == pmix_host_server.validate_credential) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_query_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbdata = cbdata;

    /* unpack the credential */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->bo, &cnt, PMIX_BYTE_OBJECT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the directives */
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* pass the requester's identity to the host */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = peer->info->pname.rank;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, valid, validate_credential, cbfunc, cd, &proc, &cd->bo, cd->info,
                     cd->ninfo);
    /* as for get_credential above: the validation results are this
     * operation's product and pmix_validation_cbfunc_t is their only
     * channel, so there is no way to carry them alongside an atomic
     * completion */
    if (PMIX_UNLIKELY(PMIX_OPERATION_SUCCEEDED == rc)) {
        pmix_show_help("help-pmix-server.txt", "atomic-completion-unsupported",
                       true, "PMIx_Validate_credential");
        rc = PMIX_ERR_NOT_SUPPORTED;
    }
    if (PMIX_SUCCESS != rc) {
        goto exit;
    }
    return PMIX_SUCCESS;

exit:
    PMIX_RELEASE(cd);
    return rc;
}

pmix_status_t pmix_server_session_ctrl(pmix_server_caddy_t *cd,
                                       pmix_buffer_t *buf,
                                       pmix_info_cbfunc_t cbfunc)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_shift_caddy_t *scd;
    pmix_proc_t proc;

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "%s recvd session ctrl request from client %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_PEER_PRINT(cd->peer));

    if (NULL == pmix_host_server.session_control) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    scd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == scd) {
        return PMIX_ERR_NOMEM;
    }
    /* the completion pair reads scd->cbdata (the server caddy nested
     * here) and takes the relfn off a wrapper caddy of its own, never
     * scd->cbfunc - so do not park the callback here as though it did */
    scd->cbdata = cd;

    /* unpack the sessionID */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &scd->sessionid, &cnt, PMIX_UINT32);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack the number of info objects */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &scd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = scd->ninfo;
    if (!pmix_bfrop_count_fits(buf, scd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the info */
    if (0 < scd->ninfo) {
        PMIX_INFO_CREATE(scd->info, scd->ninfo);
        /* we unpacked this array, so the caddy owns it - without the
         * flag the destructor leaves it behind on every path that does
         * not reach _sctrl_cbfunc's explicit free */
        scd->infocopy = true;
        cnt = scd->ninfo;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, scd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* pass the requester's identity to the host - the array this makes
     * is ours as well, even when no info was sent */
    rc = pmix_server_add_requester_id(cd->peer, &scd->info, &scd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    scd->infocopy = true;

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, cd->peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = cd->peer->info->pname.rank;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, info, session_control, cbfunc, scd, &proc, scd->sessionid, scd->info,
                     scd->ninfo);
    if (PMIX_SUCCESS != rc) {
        goto exit;
    }
    return PMIX_SUCCESS;

exit:
    PMIX_RELEASE(scd);
    return rc;
}

pmix_status_t pmix_server_resblk(pmix_server_caddy_t *cd,
                                 pmix_buffer_t *buf,
                                 pmix_op_cbfunc_t cbfunc)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_setup_caddy_t *scd;
    pmix_proc_t proc;
    pmix_resource_block_directive_t directive;

    pmix_output_verbose(2, pmix_server_globals.base_output,
                        "%s recvd resource block request from client %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        PMIX_PEER_PRINT(cd->peer));

    if (NULL == pmix_host_server.resource_block) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    scd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == scd) {
        return PMIX_ERR_NOMEM;
    }
    scd->cbdata = cd;

    /* unpack the directive */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &directive, &cnt, PMIX_RESBLOCK_DIRECTIVE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    // unpack the block name
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &scd->nspace, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack the number of units */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &scd->nunits, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = scd->nunits;
    if (!pmix_bfrop_count_fits(buf, scd->nunits, PMIX_RESOURCE_UNIT)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the resource units */
    if (0 < scd->nunits) {
        PMIX_RESOURCE_UNIT_CREATE(scd->units, scd->nunits);
        cnt = scd->nunits;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, scd->units, &cnt, PMIX_RESOURCE_UNIT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* unpack the number of info */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &scd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it reaches the allocator - see the note in
     * pmix_server_query above */
    cnt = scd->ninfo;
    if (!pmix_bfrop_count_fits(buf, scd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the info */
    if (0 < scd->ninfo) {
        PMIX_INFO_CREATE(scd->info, scd->ninfo);
        /* the setup caddy frees info only when it is told it owns it,
         * and _resopcbfunc frees only the block name - so without this
         * the array leaked on every resource block request */
        scd->copied = true;
        cnt = scd->ninfo;
        PMIX_BFROPS_UNPACK(rc, cd->peer, buf, scd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* pass the requester's identity to the host - the array this makes
     * is ours as well, even when no info was sent */
    rc = pmix_server_add_requester_id(cd->peer, &scd->info, &scd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    scd->copied = true;

    /* setup the requesting peer name */
    pmix_strncpy(proc.nspace, cd->peer->info->pname.nspace, PMIX_MAX_NSLEN);
    proc.rank = cd->peer->info->pname.rank;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, op, resource_block, cbfunc, scd, &proc, directive, scd->nspace,
                     scd->units, scd->nunits, scd->info, scd->ninfo);
    if (PMIX_SUCCESS != rc) {
        goto exit;
    }
    return PMIX_SUCCESS;

exit:
    /* the setup caddy destructor never frees nspace - it is borrowed as
     * often as it is owned - so the block name we unpacked is ours to
     * release here, exactly as _resopcbfunc does on the reply path */
    if (NULL != scd->nspace) {
        free(scd->nspace);
        scd->nspace = NULL;
    }
    PMIX_RELEASE(scd);
    return rc;
}

pmix_status_t pmix_server_refresh_cache(pmix_server_caddy_t *cd,
                                        pmix_buffer_t *buf,
                                        pmix_op_cbfunc_t cbfunc)
{
    pmix_proc_t p;
    char *nspace = NULL;
    int cnt;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_buffer_t *pbkt;
    pmix_kval_t *kv;
    PMIX_HIDE_UNUSED_PARAMS(cbfunc);

    // unpack the ID of the proc being requested
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &nspace, &cnt, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    if (NULL == nspace) {
        return PMIX_ERR_BAD_PARAM;
    }
    PMIX_LOAD_NSPACE(p.nspace, nspace);
    free(nspace);

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, cd->peer, buf, &p.rank, &cnt, PMIX_PROC_RANK);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return rc;
    }
    /* the requester must be allowed that job's data */
    if (!pmix_server_peer_may_access_nspace(cd->peer, p.nspace)) {
        return PMIX_ERR_NO_PERMISSIONS;
    }
    /* and a copy of another server's job data only if that server
     * approved the requester - otherwise we hold nothing for it */
    if (!pmix_server_peer_may_use_copy_nspace(cd->peer, p.nspace)) {
        return PMIX_ERR_NOT_FOUND;
    }

    /* Retrieve the data for the specific rank they are asking about -
     * exactly what a PMIx_Get by this requester may see of it (see the
     * note on pmix_cb_t.get_visibility). The client caches the reply with
     * no scope attached, so this must not send more. It used to fetch at
     * PMIX_REMOTE whatever the target's location, so a refresh of a peer
     * on the requester's own node brought back that peer's PMIX_REMOTE
     * copy - which a same-node reader must never be shown - and never its
     * PMIX_LOCAL data, the very data a same-node refresh is for. */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &p;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.copy = false;
    cb.get_visibility = true;
    /* our own store and the target namespace's module - see
     * pmix_gds_base_fetch_committed() */
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    /* the fetch reports its result through the macro's status argument -
     * cb.status is left at its constructed default, so packing that told
     * the client SUCCESS even when nothing was found */
    cb.status = rc;

    // pack it up
    pbkt = PMIX_NEW(pmix_buffer_t);
    if (NULL == pbkt) {
        PMIX_DESTRUCT(&cb);
        return PMIX_ERR_NOMEM;
    }
    // start with the status
    PMIX_BFROPS_PACK(rc, cd->peer, pbkt, &cb.status, 1, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(pbkt);
        PMIX_DESTRUCT(&cb);
        return rc;
    }
    PMIX_LIST_FOREACH(kv, &cb.kvs, pmix_kval_t) {
        PMIX_BFROPS_PACK(rc, cd->peer, pbkt, kv, 1, PMIX_KVAL);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(pbkt);
            PMIX_DESTRUCT(&cb);
            return rc;
        }
    }
    PMIX_DESTRUCT(&cb);

    // send it back to the requestor
    PMIX_SERVER_QUEUE_REPLY(rc, cd->peer, cd->hdr.tag, pbkt);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(pbkt);
    }

    /* we queued the reply ourselves and return SUCCESS, so the switchyard
     * will not release the caddy - we must do so here */
    PMIX_RELEASE(cd);
    return PMIX_SUCCESS;
}
