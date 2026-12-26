/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2019 Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016-2020 Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016-2018 IBM Corporation.  All rights reserved.
 * Copyright (c) 2018      Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022-2023 Triad National Security, LLC. All rights reserved.
 * Copyright (c) 2026      Jeff Squyres  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/* Standard I/O forwarding: the inbound handler for output arriving from
 * our host or another server, and the public APIs by which a host pushes
 * output at us and throttles it. */

#include "src/include/pmix_config.h"

#include "src/include/pmix_stdint.h"

#include "pmix_common.h"
#include "include/pmix_server.h"

#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
#endif
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif

#include "src/common/pmix_iof.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/ptl/base/base.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"

#include "pmix_server_ops.h"

/* defined below, beside the spawn-time inheritance it is the other half
 * of - _iofdeliver reaches for it on its miss path */
static size_t inherit_from_ancestry(const pmix_proc_t *source);

/* the channels a job's output arrives on - inheritance is about these */
#define PMIX_OUTPUT_CHANNELS \
    (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL | PMIX_FWD_STDDIAG_CHANNEL)

/* The output channels the spawn that created this job named, if it named
 * any: PMIX_FWD_STDOUT, PMIX_FWD_STDERR and PMIX_FWD_STDDIAG in the job's
 * own information, which the host registers with every server the job's
 * output may reach - see PMIx_server_register_nspace(3). NULL when the
 * job's spawn named none, or we have no record of the job */
static const pmix_iof_flags_t *named_channels(const char *nspace)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(ns->nspace, nspace)) {
            return ns->iof_flags.fwd_given ? &ns->iof_flags : NULL;
        }
    }
    return NULL;
}

void pmix_server_iof_handler(struct pmix_peer_t *pr, pmix_ptl_hdr_t *hdr,
                            pmix_buffer_t *buf, void *cbdata)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;
    pmix_proc_t source;
    pmix_iof_channel_t channel;
    pmix_byte_object_t bo;
    int32_t cnt;
    pmix_status_t rc;
    size_t refid, ninfo = 0;
    pmix_iof_req_t *req;
    pmix_info_t *info = NULL;

    PMIX_HIDE_UNUSED_PARAMS(hdr, cbdata);

    pmix_output_verbose(2, pmix_server_globals.iof_output,
                        "recvd IOF with %d bytes from %s",
                        (int) buf->bytes_used,
                        PMIX_PNAME_PRINT(&peer->info->pname));

    /* if the buffer is empty, they are simply closing the socket */
    if (0 == buf->bytes_used) {
        return;
    }
    if (!pmix_iof_sender_is_upstream(pr)) {
        return;
    }
    PMIX_BYTE_OBJECT_CONSTRUCT(&bo);

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &source, &cnt, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &channel, &cnt, PMIX_IOF_CHANNEL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &refid, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    /* the buffer must hold that many packed elements before the count
     * sizes an allocation - see pmix_bfrop_count_fits() */
    cnt = ninfo;
    if (!pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return;
    }
    if (0 < ninfo) {
        PMIX_INFO_CREATE(info, ninfo);
        cnt = ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &bo, &cnt, PMIX_BYTE_OBJECT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    /* lookup the handler for this IOF package */
    req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, refid);
    if (NULL != req && NULL != req->cbfunc) {
        req->cbfunc(refid, channel, &source, &bo, info, ninfo);
    } else {
        /* otherwise, simply write it out to the specified std IO channel */
        if (NULL != bo.bytes && 0 < bo.size) {
            pmix_iof_write_output(&source, channel, &bo);
        }
    }

cleanup:
    /* cleanup the memory */
    if (0 < ninfo) {
        PMIX_INFO_FREE(info, ninfo);
    }
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
}

/* Deliver output, on the progress thread: write it locally if we are
 * meant to, hand it to every matching registration, and cache it if
 * nobody has registered for it yet. Everything it is handed is copied
 * before it returns. This is the work PMIx_server_IOF_deliver
 * thread-shifts to, and it is what code already on the progress thread
 * calls instead of that entry point (see pmix_server_ops.h) */
/*
 * Output meant for some of the tools, not all of them.
 *
 * A server's own output - its diagnostics, among them every show_help -
 * reaches every tool registered for it, and every tool that connects is
 * registered for it. Output that concerns one request belongs to the tool
 * that made it: a parse error quoting a file one tool named is nothing to
 * another tool's user. PMIX_LOG_TARGET names who is to get it, and only
 * the registrations of those procs are served. It is not cached, since a
 * later registration is somebody else; and when no target is registered -
 * the tool has gone - it goes to the server's own stream, never to the
 * others. The rest of the info, PMIX_REQUESTOR among it, goes to the
 * target with the output, so a scheduler relaying for a tool knows whom
 * it is for.
 */
static pmix_status_t deliver_targeted(const pmix_proc_t *source, pmix_iof_channel_t channel,
                                      const pmix_byte_object_t *bo, const pmix_info_t info[],
                                      size_t ninfo, const pmix_info_t *target)
{
    const pmix_proc_t *targets = NULL;
    size_t ntargets = 0, n, k, npass = 0;
    pmix_info_t *pass = NULL;
    pmix_iof_req_t *req;
    bool found = false, match;
    pmix_status_t rc, ret = PMIX_SUCCESS;
    int i;

    /* checked, not assumed: an array of anything else is nobody, and
     * output for nobody stays here rather than going to everybody */
    if (PMIX_DATA_ARRAY == target->value.type && NULL != target->value.data.darray &&
        PMIX_PROC == target->value.data.darray->type && NULL != target->value.data.darray->array) {
        targets = (const pmix_proc_t *) target->value.data.darray->array;
        ntargets = target->value.data.darray->size;
    }
    if (0 < ninfo) {
        pass = (pmix_info_t *) calloc(ninfo, sizeof(pmix_info_t));
        if (NULL == pass) {
            return PMIX_ERR_NOMEM;
        }
        /* a shallow copy - the entries stay the caller's */
        for (n = 0; n < ninfo; n++) {
            if (!PMIX_CHECK_KEY(&info[n], PMIX_LOG_TARGET)) {
                memcpy(&pass[npass++], &info[n], sizeof(pmix_info_t));
            }
        }
    }
    for (i = 0; 0 < ntargets && i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL == req || NULL == req->requestor || NULL == req->requestor->info ||
            req->requestor->finalized) {
            continue;
        }
        match = false;
        for (k = 0; k < ntargets; k++) {
            if (PMIX_CHECK_NAMES(&targets[k], &req->requestor->info->pname)) {
                match = true;
                break;
            }
        }
        if (!match) {
            continue;
        }
        rc = pmix_iof_process_iof(channel, source, bo, pass, npass, req);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            found = true;
        } else if (PMIX_SUCCESS != rc && PMIX_SUCCESS == ret) {
            ret = rc;
        }
    }
    if (!found) {
        rc = pmix_iof_write_output(source, channel, bo);
        if (0 > rc && PMIX_SUCCESS == ret) {
            ret = rc;
        }
    }
    free(pass);
    return ret;
}

/* ------------------------------------------------------------------ */
/* output nobody has asked for yet                                     */
/* ------------------------------------------------------------------ */

/* The output held for one job. There is one of these while any is held, and
 * its entries are linked oldest first. pmix_server_globals.iof holds every
 * job's entries in the order they came */
typedef struct pmix_iof_job_t {
    struct pmix_iof_job_t *next;
    pmix_nspace_t nspace;
    size_t bytes;
    pmix_iof_cache_t *oldest;
    pmix_iof_cache_t *newest;
    bool ended;             // the host deregistered it, and "ev" is running
    pmix_event_t ev;
} pmix_iof_job_t;

static pmix_iof_job_t *iof_jobs = NULL;
static size_t iof_bytes = 0;

/* the destructor of an entry comes here, so whatever releases one - it was
 * delivered, it was dropped, the server is finalizing - keeps the account */
void pmix_server_iof_uncache(pmix_iof_cache_t *iof)
{
    pmix_iof_job_t *job = iof->job, **prev;

    if (NULL == job) {
        return;
    }
    if (NULL == iof->older) {
        job->oldest = iof->newer;
    } else {
        iof->older->newer = iof->newer;
    }
    if (NULL == iof->newer) {
        job->newest = iof->older;
    } else {
        iof->newer->older = iof->older;
    }
    job->bytes -= iof->size;
    iof_bytes -= iof->size;
    iof->job = NULL;
    if (NULL != job->oldest) {
        return;
    }
    if (job->ended) {
        pmix_event_del(&job->ev);
    }
    for (prev = &iof_jobs; NULL != *prev; prev = &(*prev)->next) {
        if (*prev == job) {
            *prev = job->next;
            break;
        }
    }
    free(job);
}

static void drop_cached(pmix_iof_cache_t *iof)
{
    pmix_list_remove_item(&pmix_server_globals.iof, &iof->super);
    PMIX_RELEASE(iof);
}

static bool job_registered(const char *nspace)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strncmp(ns->nspace, nspace, PMIX_MAX_NSLEN)) {
            return true;
        }
    }
    return false;
}

/* The account for output of this job. One that has ended still takes what
 * comes late - but not for a new job the host has given the same name */
static pmix_iof_job_t *find_job(const char *nspace)
{
    pmix_iof_job_t *job;

    for (job = iof_jobs; NULL != job; job = job->next) {
        if (0 == strncmp(job->nspace, nspace, PMIX_MAX_NSLEN) &&
            !(job->ended && job_registered(nspace))) {
            return job;
        }
    }
    return NULL;
}

static void ended_job_timeout(int sd, short args, void *cbdata)
{
    pmix_iof_job_t *job = (pmix_iof_job_t *) cbdata;
    pmix_iof_cache_t *iof, *newer;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* the account goes with its last entry */
    for (iof = job->oldest; NULL != iof; iof = newer) {
        newer = iof->newer;
        drop_cached(iof);
    }
}

static void job_has_ended(pmix_iof_job_t *job)
{
    struct timeval tv = {pmix_server_globals.iof_ended_hold, 0};

    job->ended = true;
    pmix_event_evtimer_set(pmix_globals.evbase, &job->ev, ended_job_timeout, job);
    pmix_event_evtimer_add(&job->ev, &tv);
}

void pmix_server_iof_job_ended(const char *nspace)
{
    pmix_iof_job_t *job;

    for (job = iof_jobs; NULL != job; job = job->next) {
        if (!job->ended && 0 == strncmp(job->nspace, nspace, PMIX_MAX_NSLEN)) {
            job_has_ended(job);
            return;
        }
    }
}

/* Hold output until someone asks for it. Both bounds are kept by dropping
 * the oldest: a job's own, for its share of the memory, and anyone's, for
 * the whole of it and for the number of entries. Output that would not fit
 * by itself is not held */
static pmix_status_t cache_output(const pmix_proc_t *source, pmix_iof_channel_t channel,
                                  const pmix_byte_object_t *bo, const pmix_info_t info[],
                                  size_t ninfo)
{
    const size_t limit = pmix_server_globals.max_iof_cache_bytes;
    pmix_iof_cache_t *iof;
    pmix_iof_job_t *job;
    size_t n, sz, size;

    /* a bound of zero entries means "do not cache" */
    if (0 == pmix_server_globals.max_iof_cache) {
        return PMIX_SUCCESS;
    }
    size = sizeof(pmix_iof_cache_t) + sizeof(pmix_byte_object_t) + bo->size +
           ninfo * sizeof(pmix_info_t);
    for (n = 0; n < ninfo; n++) {
        if (PMIX_SUCCESS == PMIx_Info_get_size(&info[n], &sz)) {
            size += sz;
        }
    }
    if (0 < limit) {
        if (limit / 4 < size) {
            return PMIX_SUCCESS;
        }
        /* the account goes when its last entry does, so look again */
        while (NULL != (job = find_job(source->nspace)) && limit / 4 - size < job->bytes) {
            drop_cached(job->oldest);
        }
    }
    while (pmix_server_globals.max_iof_cache <= pmix_list_get_size(&pmix_server_globals.iof) ||
           (0 < limit && limit - size < iof_bytes)) {
        drop_cached((pmix_iof_cache_t *) pmix_list_get_first(&pmix_server_globals.iof));
    }

    /* Nothing downstream of these allocations would screen a NULL. Dropping
     * the bytes is the honest answer to being out of memory: they were
     * headed for a cache nobody has yet asked to read */
    iof = PMIX_NEW(pmix_iof_cache_t);
    if (NULL == iof) {
        goto nomem;
    }
    memcpy(&iof->source, source, sizeof(pmix_proc_t));
    iof->channel = channel;
    PMIX_BYTE_OBJECT_CREATE(iof->bo, 1);
    if (NULL == iof->bo) {
        goto nomem;
    }
    if (0 < bo->size) {
        iof->bo->bytes = (char *) malloc(bo->size);
        if (NULL == iof->bo->bytes) {
            goto nomem;
        }
        memcpy(iof->bo->bytes, bo->bytes, bo->size);
        iof->bo->size = bo->size;
    }
    if (0 < ninfo) {
        PMIX_INFO_CREATE(iof->info, ninfo);
        if (NULL == iof->info) {
            goto nomem;
        }
        iof->ninfo = ninfo;
        for (n = 0; n < ninfo; n++) {
            PMIX_INFO_XFER(&iof->info[n], &info[n]);
        }
    }

    job = find_job(source->nspace);
    if (NULL == job) {
        job = (pmix_iof_job_t *) calloc(1, sizeof(pmix_iof_job_t));
        if (NULL == job) {
            goto nomem;
        }
        PMIX_LOAD_NSPACE(job->nspace, source->nspace);
        job->next = iof_jobs;
        iof_jobs = job;
        if (pmix_server_nspace_has_ended(job->nspace)) {
            /* none of it was held when the host deregistered the job */
            job_has_ended(job);
        }
    }
    iof->job = job;
    iof->size = size;
    iof->older = job->newest;
    if (NULL == job->newest) {
        job->oldest = iof;
    } else {
        job->newest->newer = iof;
    }
    job->newest = iof;
    job->bytes += size;
    iof_bytes += size;
    pmix_list_append(&pmix_server_globals.iof, &iof->super);
    return PMIX_SUCCESS;

nomem:
    if (NULL != iof) {
        PMIX_RELEASE(iof);
    }
    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
    return PMIX_ERR_NOMEM;
}

/* Some job's output files are not written because their writer may not - so
 * it is worth asking whether this one's are, when its output is sent to
 * somebody else */
static bool files_refused = false;

/* A job's output did not go where its parent's does, or its output files
 * are not written: its permissions kept the output from whoever is there, or
 * that is not a process that may write its files. Tell the job's processes,
 * once. Only a process that asked for this event by name hears of it - it
 * is no reason for one to end */
static void tell_refused(const pmix_proc_t *source, bool sent)
{
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_info_t info[3];
    pmix_proc_t job;
    pmix_status_t rc;
    size_t n;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(ns->nspace, source->nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || nptr->iof_refusal_told ||
        !(sent ? nptr->iof_files_refused : nptr->iof_refused)) {
        return;
    }
    nptr->iof_refusal_told = true;
    PMIX_LOAD_PROCID(&job, source->nspace, PMIX_RANK_WILDCARD);
    PMIx_Info_load(&info[0], PMIX_EVENT_CUSTOM_RANGE, &job, PMIX_PROC);
    PMIx_Info_load(&info[1], PMIX_EVENT_AFFECTED_PROC, source, PMIX_PROC);
    PMIx_Info_load(&info[2], PMIX_EVENT_NON_DEFAULT, NULL, PMIX_BOOL);
    rc = pmix_server_notify_event_proxy(PMIX_ERR_IOF_FAILURE, &pmix_globals.myid,
                                        PMIX_RANGE_CUSTOM, info, 3, true, NULL, NULL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    for (n = 0; n < 3; n++) {
        PMIx_Info_destruct(&info[n]);
    }
}

pmix_status_t pmix_server_iof_deliver_local(const pmix_proc_t *source,
                                            pmix_iof_channel_t channel,
                                            const pmix_byte_object_t *bo,
                                            const pmix_info_t info[], size_t ninfo)
{
    pmix_iof_req_t *req;
    bool found = false;
    bool outputlocal;
    const pmix_iof_flags_t *named;
    int i;
    size_t n;
    /* the local write used to be unconditional and was what first set this;
     * skipping it must not leave the completion status undefined */
    pmix_status_t rc = PMIX_SUCCESS;
    /* what the host is told. The delivery walk serves every registration,
     * so the transient status of the last one it happened to look at is
     * not the result of the call - a pack failure on request N used to be
     * erased by request N+1 declining (which is reported as PMIX_SUCCESS),
     * and a delivery that reached every subscriber was reported failed
     * whenever the last array slot happened to be the one that broke.
     * Record the first real failure and keep going */
    pmix_status_t ret = PMIX_SUCCESS;

    pmix_output_verbose(2, pmix_server_globals.iof_output,
                        "PMIX:SERVER delivering IOF from %s on channel %s with %d bytes",
                        PMIX_NAME_PRINT(source),
                        PMIx_IOF_channel_string(channel),
                        (int)bo->size);

    /* for some of the tools only - see deliver_targeted() */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_LOG_TARGET)) {
            return deliver_targeted(source, channel, bo, info, ninfo, &info[n]);
        }
    }

    /* The host may be handing us output that is not ours to emit - a runtime
     * relaying another node's output to us solely because a tool attached
     * here asked for it is the case this exists for. Writing it out again
     * here would duplicate whatever the server that owns those processes
     * already wrote, and with output-to-file directives in play that means
     * two servers writing the same file. So let the host say so per
     * delivery, using the same attribute that says it at registration. */
    outputlocal = true;
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_IOF_LOCAL_OUTPUT)) {
            outputlocal = PMIX_INFO_TRUE(&info[n]);
            break;
        }
    }

    /* output it locally if requested. A job whose spawn named its output
     * channels has on our own stdout and stderr only the channels it
     * named true; its output files are written as always */
    if (outputlocal) {
        named = named_channels(source->nspace);
        if (NULL != named && 0 == (channel & named->fwd)) {
            /* a channel that does not follow the parent's is not wanted in
             * the parent's files either */
            if (!named->files_inherited) {
                rc = pmix_iof_write_output_files(source, channel, bo);
            }
        } else {
            rc = pmix_iof_write_output(source, channel, bo);
        }
        if (0 > rc) {
            return rc;
        }
    }

    /* cycle across our list of IOF requests and see who wants
     * this channel from this source */
    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL == req) {
            continue;
        }
        rc = pmix_iof_process_iof(channel, source, bo, info, ninfo, req);
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            /* flag that we do have at least one registrant for this info,
             * so there is no need to cache it */
            found = true;
        } else if (PMIX_SUCCESS != rc && PMIX_SUCCESS == ret) {
            ret = rc;
        }
    }

    /* Nobody here is subscribed to this namespace - but it may be the
     * child of one they are. Ask before the bytes go into the cache to
     * age out: this is the only point at which the server that RECEIVES
     * a spawned job's output gets to make the inheritance decision, and
     * on a multi-node DVM it is not the server that processed the spawn.
     * A match leaves clones behind, so the walk above answers every
     * later chunk and this runs once per namespace rather than once per
     * chunk. */
    if (!found && 0 < inherit_from_ancestry(source)) {
        for (i = 0; i < pmix_globals.iof_requests.size; i++) {
            req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
            if (NULL == req) {
                continue;
            }
            rc = pmix_iof_process_iof(channel, source, bo, info, ninfo, req);
            if (PMIX_OPERATION_SUCCEEDED == rc) {
                found = true;
            } else if (PMIX_SUCCESS != rc && PMIX_SUCCESS == ret) {
                ret = rc;
            }
        }
    }

    if (!found || files_refused) {
        tell_refused(source, found);
    }

    /* if nobody has registered for this yet, then cache it */
    if (!found) {
        pmix_output_verbose(2, pmix_server_globals.iof_output,
                            "PMIx:SERVER caching IOF %d",
                            (int)bo->size);
        rc = cache_output(source, channel, bo, info, ninfo);
        if (PMIX_SUCCESS != rc) {
            ret = rc;
        }
    }

    return ret;
}

/* the progress-thread half of PMIx_server_IOF_deliver */
static void _iofdeliver(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_status_t ret;

    PMIX_ACQUIRE_OBJECT(cd);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    ret = pmix_server_iof_deliver_local(cd->procs, cd->channels, cd->bo, cd->info, cd->ninfo);

    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(ret, cd->cbdata);
    }

    /* release the caddy */
    cd->procs = NULL;
    cd->nprocs = 0;
    cd->info = NULL;
    cd->ninfo = 0;
    cd->bo = NULL;
    PMIX_RELEASE(cd);
}

pmix_status_t PMIx_server_IOF_deliver(const pmix_proc_t *source, pmix_iof_channel_t channel,
                                      const pmix_byte_object_t *bo, const pmix_info_t info[],
                                      size_t ninfo, pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_lock_t mylock;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* This is a public entry point, so the host can hand us anything, and
     * neither of these two is optional the way "info" is - the man page
     * describes both as pointers to the thing being delivered. Both are
     * dereferenced on the progress thread, the source by the verbose line
     * whose arguments are evaluated whether or not the channel is open.
     * Same rule as the process-set entry points in pmix_server_pset.c */
    if (NULL == source || NULL == bo) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* need to threadshift this request */
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->procs = (pmix_proc_t *) source;
    cd->nprocs = 1;
    cd->channels = channel;
    cd->bo = (pmix_byte_object_t *) bo;
    cd->info = (pmix_info_t *) info;
    cd->ninfo = ninfo;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_IOF_deliver")) {
            /* we are ON the progress thread, so waiting for the event we
             * would post is waiting for ourselves - answer rather than
             * hang. The caller wanted the blocking form; the non-blocking
             * one works fine from here. The caddy is only borrowing the
             * caller's proc and byte object, and its destructor frees both
             * unconditionally - detach them as _iofdeliver does before
             * handing the caddy back */
            cd->procs = NULL;
            cd->nprocs = 0;
            cd->bo = NULL;
            PMIX_RELEASE(cd);
            return PMIX_ERR_WOULD_BLOCK;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _iofdeliver);
        PMIX_WAIT_THREAD(&mylock);
        rc = mylock.status;
        PMIX_DESTRUCT_LOCK(&mylock);
        if (PMIX_SUCCESS == rc) {
            rc = PMIX_OPERATION_SUCCEEDED;
        }
        return rc;
    }

    PMIX_THREADSHIFT(cd, _iofdeliver);
    return PMIX_SUCCESS;
}

static void _iofflowcontrol(int sd, short args, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(cd);

    rc = pmix_iof_flow_control(cd->procs, cd->channels, cd->xoff,
                               cd->info, cd->ninfo);

    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(rc, cd->cbdata);
    }

    /* the caddy is only borrowing the caller's arrays */
    cd->procs = NULL;
    cd->nprocs = 0;
    cd->info = NULL;
    cd->ninfo = 0;
    PMIX_RELEASE(cd);
}

pmix_status_t PMIx_server_IOF_flow_control(const pmix_proc_t *source,
                                           pmix_iof_channel_t channel,
                                           bool xoff,
                                           const pmix_info_t directives[], size_t ndirs,
                                           pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_setup_caddy_t *cd;
    pmix_lock_t mylock;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* only stdin can be flow controlled - reject anything else here so
     * the caller finds out before we go anywhere near the event base */
    if (!(PMIX_FWD_STDIN_CHANNEL & channel)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* need to threadshift this request - it walks the client array and
     * the stdin read event, both of which belong to the progress thread */
    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->procs = (pmix_proc_t *) source;
    cd->nprocs = (NULL == source) ? 0 : 1;
    cd->channels = channel;
    cd->xoff = xoff;
    cd->info = (pmix_info_t *) directives;
    cd->ninfo = ndirs;
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* if the provided callback is NULL, then substitute
     * our own internal cbfunc and block here */
    if (NULL == cbfunc) {
        if (pmix_progress_thread_check_blocking("PMIx_server_IOF_flow_control")) {
            /* we are ON the progress thread, so waiting for the event we
             * would post is waiting for ourselves - answer rather than
             * hang. The caller wanted the blocking form; the non-blocking
             * one works fine from here. Detach the caller's proc first -
             * the caddy is only borrowing it, but its destructor frees it
             * unconditionally */
            cd->procs = NULL;
            cd->nprocs = 0;
            PMIX_RELEASE(cd);
            return PMIX_ERR_WOULD_BLOCK;
        }
        PMIX_CONSTRUCT_LOCK(&mylock);
        cd->opcbfunc = pmix_server_lock_opcbfunc;
        cd->cbdata = &mylock;
        PMIX_THREADSHIFT(cd, _iofflowcontrol);
        PMIX_WAIT_THREAD(&mylock);
        rc = mylock.status;
        PMIX_DESTRUCT_LOCK(&mylock);
        if (PMIX_SUCCESS == rc) {
            rc = PMIX_OPERATION_SUCCEEDED;
        }
        return rc;
    }

    PMIX_THREADSHIFT(cd, _iofflowcontrol);
    return PMIX_SUCCESS;
}

/* Hand the output already in the cache to the subscriptions just built
 * for a job. A job's first bytes routinely beat its own spawn reply back
 * to us, so without this the opening lines of every spawned job are lost.
 *
 * This is driven by namespace rather than by one request because a job
 * can inherit more than one watcher, and a cache entry is consumed the
 * moment it is forwarded: draining per-request would give the cached
 * head of the stream to whichever watcher happened to be cloned first
 * and the rest of it to all of them. Every request naming the job is
 * offered each entry, and the entry is dropped once anyone took it. */
static void drain_cache(const char *nspace)
{
    pmix_iof_cache_t *iof, *ionext;
    pmix_iof_req_t *req;
    pmix_status_t rc;
    bool taken;
    int i;

    PMIX_LIST_FOREACH_SAFE (iof, ionext, &pmix_server_globals.iof, pmix_iof_cache_t) {
        taken = false;
        for (i = 0; i < pmix_globals.iof_requests.size; i++) {
            req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
            if (NULL == req || 0 == req->nprocs) {
                continue;
            }
            if (!PMIX_CHECK_NSPACE(req->procs[0].nspace, nspace)) {
                continue;
            }
            /* the source still has to match, so an entry from some other
             * job is simply declined here */
            rc = pmix_iof_process_iof(iof->channel, &iof->source, iof->bo,
                                      iof->info, iof->ninfo, req);
            if (PMIX_OPERATION_SUCCEEDED == rc) {
                taken = true;
            }
        }
        if (taken) {
            /* remove it from the list since it has now been forwarded */
            pmix_list_remove_item(&pmix_server_globals.iof, &iof->super);
            PMIX_RELEASE(iof);
        }
    }
}

/* Clone every subscription covering "parent" onto "nspace".
 *
 * "The parent's settings" are not recorded anywhere as settings - what
 * exists is the set of live subscriptions covering the spawning process's
 * own job, which is the same thing seen from the other end: whoever is
 * receiving the parent job's output is who should receive the child's.
 * So each matching request is cloned onto the child's namespace with the
 * same requestor, channels and formatting.
 *
 * The clone keeps the original's remote_id deliberately, so the child's
 * output arrives at the requestor under the same handler id the parent's
 * does and is treated identically there.
 *
 * Returns the number of subscriptions cloned - zero means nobody is
 * watching that parent here.
 */
/* Does the job name output files, and somebody else to write them? */
static bool has_file_writer(const pmix_namespace_t *nptr)
{
    return NULL != nptr && nptr->iof_flags.writer_given &&
           (NULL != nptr->iof_flags.file || NULL != nptr->iof_flags.directory);
}

/* Is "req" already cloned onto "nspace"? Output on a channel the clone
 * does not carry matches nothing here, and asks for the clone again */
static bool already_cloned(const pmix_iof_req_t *req, const char *nspace)
{
    pmix_iof_req_t *r;
    int i;

    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        r = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL != r && r->inherited && r->requestor == req->requestor &&
            r->remote_id == req->remote_id && 1 == r->nprocs &&
            PMIX_CHECK_NSPACE(r->procs[0].nspace, nspace)) {
            return true;
        }
    }
    return false;
}

/* Clone the subscriptions covering "parent" onto the job "nspace", on the
 * channels in "mask" only. Returns how many of them now cover the job,
 * counting any cloned already */
static size_t clone_iof_reqs(const pmix_proc_t *parent, const char *nspace,
                             pmix_iof_channel_t mask)
{
    pmix_iof_req_t *req, *nreq;
    size_t m, ninherited = 0, ncovered = 0;
    int i, limit, idx;
    pmix_namespace_t *ns, *child = NULL;
    pmix_iof_channel_t channels;
    bool named_files;

    /* the child job - its permissions decide who may follow into it. A
     * job the host never registered with us has no owner here, so only
     * root and our own user can */
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, nspace)) {
            child = ns;
            break;
        }
    }
    named_files = has_file_writer(child);

    /* the array grows as we add to it, so bound the walk to what was
     * there when we started - a clone can never be its own parent */
    limit = pmix_globals.iof_requests.size;
    for (i = 0; i < limit; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL == req) {
            continue;
        }
        /* a request with no requestor peer was registered by this process
         * for itself and is delivered through its own callback; there is
         * nothing about it to give the child. The same screens
         * pmix_iof_process_iof applies before forwarding apply here
         * before cloning - a request it would refuse is not worth
         * inheriting - and the info read is load-bearing rather than
         * defensive, because the verbose line below dereferences it */
        if (NULL == req->requestor || NULL == req->requestor->info ||
            req->requestor->finalized) {
            continue;
        }
        if (PMIX_FWD_NO_CHANNELS == req->channels) {
            continue;
        }
        /* does it cover the job the spawning process belongs to? A
         * request registered for the job as a whole carries
         * PMIX_RANK_WILDCARD, which PMIX_CHECK_PROCID matches */
        for (m = 0; m < req->nprocs; m++) {
            if (PMIX_CHECK_PROCID(parent, &req->procs[m])) {
                break;
            }
        }
        if (m >= req->nprocs) {
            continue;
        }
        /* the subscription follows into the child job only if its
         * requester may access that job - see docs/hosts/access-control.rst */
        if (!pmix_server_peer_permitted(req->requestor, child)) {
            if (NULL != child) {
                /* reported when there is output - see tell_refused() */
                child->iof_refused = true;
            }
            continue;
        }
        /* only the channels the job is to have - but whoever writes its
         * output files is sent them all, and told which are for the files
         * alone (add_writer_directives() in pmix_iof.c). One that may not
         * write them is sent nothing: they are where the output was to go */
        channels = req->channels;
        if (!named_files ||
            !PMIX_CHECK_NAMES(&child->iof_flags.writer, &req->requestor->info->pname)) {
            channels &= mask;
        } else if (!pmix_iof_writer_is_owner(child, req->requestor)) {
            child->iof_refused = true;
            child->iof_files_refused = true;
            files_refused = true;
            continue;
        }
        if (PMIX_FWD_NO_CHANNELS == channels) {
            continue;
        }
        if (already_cloned(req, nspace)) {
            ++ncovered;
            continue;
        }

        nreq = PMIX_NEW(pmix_iof_req_t);
        if (NULL == nreq) {
            /* break rather than return: the clones already made are live
             * subscriptions, and the cached head of the stream still has
             * to be handed to them by the drain below */
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            break;
        }
        PMIX_PROC_CREATE(nreq->procs, 1);
        if (NULL == nreq->procs) {
            PMIX_RELEASE(nreq);
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            break;
        }
        nreq->nprocs = 1;
        PMIX_LOAD_PROCID(&nreq->procs[0], nspace, PMIX_RANK_WILDCARD);
        PMIX_RETAIN(req->requestor);
        nreq->requestor = req->requestor;
        nreq->channels = channels;
        nreq->remote_id = req->remote_id;
        /* who this was inherited from, for the requestor's formatting -
         * see PMIX_IOF_JOB_DIRECTIVES */
        PMIX_XFER_PROCID(&nreq->inherited_from, parent);
        nreq->inherited = true;
        /* a shallow copy of the flags owns nothing - see the note in
         * pmix_server_process_iof below */
        nreq->flags = req->flags;
        nreq->flags.file = NULL;
        nreq->flags.directory = NULL;
        /* the add is what puts the clone somewhere it can be found and
         * eventually freed; a table that could not grow leaves it
         * orphaned, and its retain on the requestor with it */
        idx = pmix_pointer_array_add(&pmix_globals.iof_requests, nreq);
        if (0 > idx) {
            PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
            PMIX_RELEASE(nreq);
            break;
        }
        nreq->local_id = (size_t) idx;
        ++ninherited;

        pmix_output_verbose(2, pmix_server_globals.iof_output,
                            "PMIx:SERVER job %s inheriting %s forwarding to %s from %s",
                            nspace, PMIx_IOF_channel_string(nreq->channels),
                            PMIX_PNAME_PRINT(&req->requestor->info->pname),
                            PMIX_NAME_PRINT(parent));
    }
    /* every clone exists now, so the cached head of the stream can be
     * shared out among all of them */
    if (0 < ninherited) {
        drain_cache(nspace);
    }
    return ninherited + ncovered;
}

/* Does the host allow this job to inherit? PMIX_IOF_INHERIT is job-level
 * information the host supplies with the spawned namespace, so it reaches
 * every server the namespace is registered with - which matters, because
 * the two places that ask are on different daemons. Absent means yes: a
 * host says nothing unless it is turning inheritance off.
 *
 * "Absent" and "we have never heard of this namespace" are the same
 * answer here, and deliberately so at the only site where they can
 * differ - see inherit_parent_iof() below.
 */
static bool iof_inherit_allowed(const char *nspace)
{
    pmix_cb_t cb;
    pmix_info_t optional;
    pmix_kval_t *kv;
    pmix_proc_t wild;
    pmix_status_t rc;
    bool allowed = true;

    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_LOAD_PROCID(&wild, nspace, PMIX_RANK_WILDCARD);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = &wild;
    cb.key = PMIX_IOF_INHERIT;
    cb.info = &optional;
    cb.ninfo = 1;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs);
        /* the union must not be read until the type says which member is
         * live - this is host-supplied data */
        if (NULL != kv && NULL != kv->value && PMIX_BOOL == kv->value->type) {
            allowed = kv->value->data.flag;
        }
        if (NULL != kv) {
            PMIX_RELEASE(kv);
        }
    }
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&optional);

    return allowed;
}

/* Which of its parent's output channels does this job inherit?
 *
 * A job whose spawn named its output channels inherits exactly those set
 * true - the spawn decided, and the host's PMIX_IOF_INHERIT is not
 * consulted. The server that took the request knows them from the request
 * itself; every other server knows them from the job-level information
 * the host registered (see named_channels()). A job whose spawn named
 * none inherits every channel, unless the host says no. */
pmix_iof_channel_t pmix_server_iof_inherit_mask(const char *nspace)
{
    const pmix_iof_flags_t *named = named_channels(nspace);

    if (NULL != named) {
        return named->fwd & PMIX_OUTPUT_CHANNELS;
    }
    return iof_inherit_allowed(nspace) ? PMIX_OUTPUT_CHANNELS : PMIX_FWD_NO_CHANNELS;
}

/* Give the child job the output forwarding its parent has, at the moment
 * the spawn completes. The spawning process is the parent, and it is a
 * local client of ours - so this only ever finds anything on the server
 * that processed the spawn. See inherit_from_ancestry() for the other
 * half, which runs where the output arrives.
 *
 * This is the one site where "the host said nothing" and "we cannot ask
 * yet" are distinguishable and must not be conflated. We run from the
 * spawn COMPLETION, and whether the child's namespace has been
 * registered with this server by now is up to the host - a daemon
 * hosting none of the child's processes may never register it at all. A
 * fetch that finds nothing there would read as "inherit", which is the
 * wrong way to be wrong: it would clone against the host's wishes and
 * nothing would take the clone back. So an unknown namespace defers to
 * the delivery-time half, which cannot run before the namespace exists
 * and therefore always has a real answer.
 */
static size_t inherit_parent_iof(pmix_setup_caddy_t *cd, char nspace[])
{
    pmix_proc_t parent;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_iof_channel_t mask;

    if (NULL == cd->peer || NULL == cd->peer->info) {
        return 0;
    }

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(ns->nspace, nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr) {
        pmix_output_verbose(2, pmix_server_globals.iof_output,
                            "PMIx:SERVER job %s not registered here yet - "
                            "leaving inheritance to delivery", nspace);
        return 0;
    }
    /* the request on hand says which channels, if it named any - a host
     * need not have registered them with the job */
    if (cd->inherit_iof) {
        mask = iof_inherit_allowed(nspace) ? PMIX_OUTPUT_CHANNELS : PMIX_FWD_NO_CHANNELS;
    } else {
        mask = cd->channels & PMIX_OUTPUT_CHANNELS;
    }
    if (PMIX_FWD_NO_CHANNELS == mask && !has_file_writer(nptr)) {
        pmix_output_verbose(2, pmix_server_globals.iof_output,
                            "PMIx:SERVER job %s does not inherit output forwarding",
                            nspace);
        return 0;
    }

    PMIX_LOAD_PROCID(&parent, cd->peer->info->pname.nspace,
                     cd->peer->info->pname.rank);

    return clone_iof_reqs(&parent, nspace, mask);
}

/* How far the ancestry walk below will climb: PMIX_IOF_MAX_ANCESTRY,
 * in pmix_iof.h, which a tool's walk for formatting shares */

/* Who spawned the job this process belongs to?
 *
 * PMIX_PARENT_ID is per-process job data supplied by the host, so it is
 * available on any server the namespace was registered with - including
 * ones that had nothing to do with the spawn, which is the entire point
 * of the caller. A host that records it for the job as a whole rather
 * than per rank (pmix_pfexec does) is answered by the second fetch.
 */
static bool get_parent_id(const pmix_proc_t *proc, pmix_proc_t *parent)
{
    pmix_cb_t cb;
    pmix_info_t optional;
    pmix_kval_t *kv;
    pmix_proc_t wild;
    pmix_status_t rc;
    bool found = false;
    int pass;

    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_LOAD_PROCID(&wild, proc->nspace, PMIX_RANK_WILDCARD);

    for (pass = 0; pass < 2 && !found; pass++) {
        if (1 == pass && PMIX_RANK_WILDCARD == proc->rank) {
            break;      // the second fetch would repeat the first
        }
        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        cb.proc = (0 == pass) ? (pmix_proc_t *) proc : &wild;
        cb.key = PMIX_PARENT_ID;
        cb.info = &optional;
        cb.ninfo = 1;
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
        if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
            kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs);
            /* the union must not be read until the type says which member
             * is live, and PMIX_PROC carries a pointer that a mistyped or
             * truncated store can leave NULL */
            if (NULL != kv && NULL != kv->value && PMIX_PROC == kv->value->type &&
                NULL != kv->value->data.proc) {
                PMIX_LOAD_PROCID(parent, kv->value->data.proc->nspace,
                                 kv->value->data.proc->rank);
                found = true;
            }
            if (NULL != kv) {
                PMIX_RELEASE(kv);
            }
        }
        PMIX_DESTRUCT(&cb);
    }
    PMIX_INFO_DESTRUCT(&optional);

    return found;
}

void pmix_server_iof_inherit(pmix_namespace_t *nptr)
{
    pmix_namespace_t *ns;
    pmix_proc_t child, parent;

    if (PMIX_FWD_NO_CHANNELS == pmix_server_iof_inherit_mask(nptr->nspace)) {
        return;
    }
    PMIX_LOAD_PROCID(&child, nptr->nspace, 0);
    if (!get_parent_id(&child, &parent)) {
        return;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (ns != nptr && PMIX_CHECK_NSPACE(ns->nspace, parent.nspace)) {
            pmix_iof_inherit_format(nptr, ns);
            /* files that are left to a tool, the tool sorts out itself. And
             * only a server that is the launcher writes a job's output for
             * whoever started it: any other sends it to them */
            if (!ns->iof_flags.writer_given && pmix_globals.iof_flags.local_output) {
                pmix_iof_inherit_files(nptr, ns);
            }
            return;
        }
    }
}

/* The delivery-time half of inheritance: output has arrived for a
 * namespace nobody here is subscribed to. Before it is cached and lost,
 * ask whether it belongs to a job that was SPAWNED by one somebody here
 * IS subscribed to - a subscription covering a parent job covers its
 * children.
 *
 * This is what makes inheritance work when the spawn was processed
 * somewhere else. pmix_server_process_iof() runs on the server hosting
 * the spawning process, which on a multi-node DVM is not the server
 * holding the watching tool's subscription; this runs on the server the
 * output actually reaches, which is that one. Neither needs the other to
 * have happened, and no subscription crosses the wire.
 *
 * The walk is transitive because "treated the way its parent is treated"
 * says nothing about depth - a grandchild of a watched job is watched.
 * It stops at the first ancestor anybody here is subscribed to: once the
 * clones exist, that generation's watchers are this namespace's watchers.
 *
 * A match CLONES rather than delivering once, so every later chunk from
 * this namespace takes the ordinary path above. That costs one entry per
 * watcher and gives the fallback the same lifetime the spawn-time clones
 * have; re-deriving it per chunk would put a datastore fetch in front of
 * every line of a watched job's output.
 */
static size_t inherit_from_ancestry(const pmix_proc_t *source)
{
    pmix_proc_t anc, parent;
    pmix_namespace_t *ns, *nptr = NULL;
    pmix_iof_channel_t mask;
    size_t ninherited;
    int depth;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(ns->nspace, source->nspace)) {
            nptr = ns;
            break;
        }
    }

    /* The job's and the host's decision, read where it is reliable: output
     * cannot arrive for a namespace this server has not been told about,
     * so unlike the spawn-time site there is no "cannot ask yet" here. */
    mask = pmix_server_iof_inherit_mask(source->nspace);
    if (PMIX_FWD_NO_CHANNELS == mask && !has_file_writer(nptr)) {
        pmix_output_verbose(2, pmix_server_globals.iof_output,
                            "PMIx:SERVER job %s does not inherit output forwarding",
                            source->nspace);
        return 0;
    }

    PMIX_LOAD_PROCID(&anc, source->nspace, source->rank);

    for (depth = 0; depth < PMIX_IOF_MAX_ANCESTRY; depth++) {
        if (!get_parent_id(&anc, &parent)) {
            return 0;       // no parent recorded - this job is a root
        }
        if (PMIX_CHECK_NSPACE(parent.nspace, anc.nspace)) {
            return 0;       // a job cannot have spawned itself
        }
        ninherited = clone_iof_reqs(&parent, source->nspace, mask);
        if (0 < ninherited) {
            pmix_output_verbose(2, pmix_server_globals.iof_output,
                                "PMIx:SERVER job %s inherited %d subscription(s) "
                                "from ancestor %s at delivery",
                                source->nspace, (int) ninherited,
                                PMIX_NAME_PRINT(&parent));
            return ninherited;
        }
        PMIX_LOAD_PROCID(&anc, parent.nspace, parent.rank);
    }

    return 0;
}

pmix_status_t pmix_server_process_iof(pmix_setup_caddy_t *cd,
                                      char nspace[])
{
    pmix_iof_req_t *req;
    int idx;

    /* guard against a host reporting success without a namespace, as
     * the rest of the spawn reply path does */
    if (NULL == nspace || '\0' == nspace[0]) {
        return PMIX_SUCCESS;
    }

    /* A spawn from a process of a job takes its parent's forwarding: on
     * every channel when the request named none, and on those it named
     * true when it named any. If the parent has nobody watching it, there
     * is nowhere for the child's output to go either. We deliberately do
     * NOT forward it to the spawner: output is never forwarded to an
     * application process, which would only emit it on its own stdout
     * for the runtime to pick up and forward again. A tool is not a
     * member of a job, so what it asks for is forwarded to it */
    if (cd->inherit_iof || !cd->iof_to_requester) {
        if (0 == inherit_parent_iof(cd, nspace)) {
            pmix_output_verbose(2, pmix_server_globals.iof_output,
                                "PMIx:SERVER job %s has nothing to inherit - "
                                "its parent's output is not being forwarded",
                                nspace);
        }
        return PMIX_SUCCESS;
    }

    // if no channels to forward, just return success
    if (PMIX_FWD_NO_CHANNELS == cd->channels) {
        return PMIX_SUCCESS;
    }

    /* record the request */
    req = PMIX_NEW(pmix_iof_req_t);
    if (NULL == req) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(cd->peer);
    req->requestor = cd->peer;
    req->nprocs = 1;
    PMIX_PROC_CREATE(req->procs, req->nprocs);
    if (NULL == req->procs) {
        /* what follows is a load, not an unpack, so nothing downstream
         * would screen a NULL here - the same reason pmix_server_iofreg
         * checks its own proc allocation */
        PMIX_RELEASE(req);
        return PMIX_ERR_NOMEM;
    }
    PMIX_LOAD_PROCID(&req->procs[0], nspace, PMIX_RANK_WILDCARD);
    req->channels = cd->channels;
    /* a shallow copy of the flags owns nothing: file and directory are
     * strdup'ed by the flag parser and freed with the caddy, which goes
     * away long before this request does. The client and tool sides of
     * the same copy say so explicitly - do the same here */
    req->flags = cd->flags;
    req->flags.file = NULL;
    req->flags.directory = NULL;
    idx = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
    if (0 > idx) {
        /* nothing else holds this request, so it would be orphaned along
         * with its retain on the requestor */
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        PMIX_RELEASE(req);
        return PMIX_ERR_NOMEM;
    }
    req->local_id = (size_t) idx;
    /* process any cached IO */
    drain_cache(nspace);
    return PMIX_SUCCESS;
}

/* the number of IOF pull requests this peer holds */
static size_t peer_iof_requests(pmix_peer_t *peer)
{
    pmix_iof_req_t *req;
    size_t held = 0;
    int i;

    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (NULL != req && req->requestor == peer) {
            ++held;
        }
    }
    return held;
}

pmix_status_t pmix_server_iofreg(pmix_peer_t *peer, pmix_buffer_t *buf,
                                 pmix_op_cbfunc_t cbfunc,
                                 void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_setup_caddy_t *cd;
    pmix_iof_req_t *req;
    size_t refid, n;
    int idx;

    pmix_output_verbose(2, pmix_server_globals.iof_output, "recvd IOF PULL request from client");

    if (NULL == pmix_host_server.iof_pull) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbdata = cbdata; // this is the pmix_server_caddy_t

    /* unpack the number of procs */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* screen the count before it sizes an allocation - see the note in
     * pmix_server_iof_handler. This one is copied again below, walking
     * the size_t rather than the int32_t the unpack consumed */
    cnt = cd->nprocs;
    if (!pmix_bfrop_count_fits(buf, cd->nprocs, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the procs */
    if (0 < cd->nprocs) {
        PMIX_PROC_CREATE(cd->procs, cd->nprocs);
        cnt = cd->nprocs;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->procs, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    /* every source must name a valid namespace - the host is asked to
     * approve these sources, and an empty namespace names no job */
    for (n = 0; n < cd->nprocs; n++) {
        if (PMIx_Nspace_invalid(cd->procs[n].nspace)) {
            rc = PMIX_ERR_BAD_PARAM;
            goto exit;
        }
    }

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the directives */
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        /* we unpacked this array, so the caddy owns it - without the flag
         * the destructor leaves it behind on every path that does not
         * reach _iofreg's explicit free, which includes every error
         * return below and _iofreg's own finalize-race early-out */
        cd->copied = true;
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }

    /* unpack the channels */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->channels, &cnt, PMIX_IOF_CHANNEL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack their local reference id */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &refid, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* refuse a request that takes the peer past its limit */
    if (0 < pmix_server_globals.max_iof_reqs_per_peer &&
        peer_iof_requests(peer) >= pmix_server_globals.max_iof_reqs_per_peer) {
        pmix_output_verbose(2, pmix_server_globals.iof_output,
                            "IOF pull request from %s:%d refused: at its limit",
                            peer->info->pname.nspace, peer->info->pname.rank);
        rc = PMIX_ERR_OUT_OF_RESOURCE;
        goto exit;
    }

    /* pass the requester's identity to the host - the array this makes
     * is ours as well, even when no directives were sent. The up-call has
     * no process argument, so the requester is named in the directives */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_server_add_requester_proc(peer, &cd->info, &cd->ninfo);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    cd->copied = true;

    /* add this peer/source/channel combination */
    req = PMIX_NEW(pmix_iof_req_t);
    if (NULL == req) {
        rc = PMIX_ERR_NOMEM;
        goto exit;
    }
    PMIX_RETAIN(peer);
    req->requestor = peer;
    req->nprocs = cd->nprocs;
    if (0 < req->nprocs) {
        PMIX_PROC_CREATE(req->procs, cd->nprocs);
        if (NULL == req->procs) {
            /* nothing screens this one: what follows is a memcpy, not an
             * unpack, so a failed allocation is a NULL destination that
             * nobody would catch */
            PMIX_RELEASE(req);
            rc = PMIX_ERR_NOMEM;
            goto exit;
        }
        memcpy(req->procs, cd->procs, req->nprocs * sizeof(pmix_proc_t));
    }
    /* the request takes its slot now, since its index is the refid the
     * client is told to use - but with no channels, so it matches no
     * output until the host approves it. Output that arrives meanwhile is
     * cached, and replayed to the requester once it is approved - see
     * _iofreg */
    req->channels = PMIX_FWD_NO_CHANNELS;
    req->remote_id = refid;
    /* the index this hands back is the refid the client is told to use,
     * so a failed add must refuse the registration rather than report a
     * garbage handler id - and the request would be orphaned besides */
    idx = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
    if (0 > idx) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        PMIX_RELEASE(req);
        rc = PMIX_ERR_NOMEM;
        goto exit;
    }
    req->local_id = (size_t) idx;
    cd->ncodes = req->local_id;
    /* hold our own reference, so the approval can tell whether the slot
     * still holds this request - the requester may finalize meanwhile,
     * which removes it, and the slot can then be reused */
    PMIX_RETAIN(req);
    cd->iofreq = req;

    /* ask the host to execute the request */
    PMIX_HOST_UPCALL(rc, op, iof_pull, cbfunc, cd, cd->procs, cd->nprocs, cd->info, cd->ninfo,
                     cd->channels);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        /* the host did it atomically - send the response. In
         * this particular case, we can just use the cbfunc
         * ourselves as it will threadshift and guarantee
         * proper handling (i.e. that the refid will be
         * returned in the response to the client) */
        cbfunc(PMIX_SUCCESS, cd);
        /* returning other than SUCCESS will cause the
         * switchyard to release the cd object */
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS == rc) {
        /* the host accepted the request and now owns cd - it will release
         * it when it invokes the callback. Falling through to the exit
         * label here would free the caddy out from under the host and
         * leave the callback operating on freed memory. */
        return PMIX_SUCCESS;
    }

    /* the host refused, so take the registration back out of the array.
     * _iofreg does exactly this when the host fails the request
     * asynchronously; the synchronous refusal left the entry behind,
     * where it pinned the requestor's peer with its retain for the life
     * of the server and went on matching output for a pull that was
     * never granted */
    pmix_pointer_array_set_item(&pmix_globals.iof_requests, req->local_id, NULL);
    PMIX_RELEASE(req);

exit:
    PMIX_RELEASE(cd);
    return rc;
}

/* Is "r" a copy of "req" that a spawned job inherited? */
static bool is_inherited_copy(const pmix_iof_req_t *r, const pmix_iof_req_t *req)
{
    return (NULL != r && r != req && r->inherited &&
            r->requestor == req->requestor && r->remote_id == req->remote_id);
}

pmix_status_t pmix_server_iofdereg(pmix_peer_t *peer, pmix_buffer_t *buf,
                                   pmix_op_cbfunc_t cbfunc,
                                   void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_setup_caddy_t *cd;
    pmix_iof_req_t *req, *r;
    size_t ninfo, refid, nprocs, m;
    int i;

    pmix_output_verbose(2, pmix_server_globals.iof_output,
                        "recvd IOF DEREGISTER from client");

    if (NULL == pmix_host_server.iof_pull) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->cbdata = cbdata; // this is the pmix_server_caddy_t

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* check the count before the "+ 1" below, which sizes the array
     * the stop directive is seeded into */
    cnt = ninfo;
    if (!pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto exit;
    }
    /* unpack the directives - note that we have to add one
     * to tell the server to stop forwarding to this channel */
    cd->ninfo = ninfo + 1;
    PMIX_INFO_CREATE(cd->info, cd->ninfo);
    if (NULL == cd->info) {
        rc = PMIX_ERR_NOMEM;
        goto exit;
    }
    /* we built this array, so the caddy owns it. Nothing else frees it:
     * unlike _iofreg, the deregistration completion has no explicit
     * free, so without the flag every deregistration leaked its
     * directives - and so did every error return below */
    cd->copied = true;
    if (0 < ninfo) {
        cnt = ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    /* add the directive to stop forwarding */
    PMIX_INFO_LOAD(&cd->info[ninfo], PMIX_IOF_STOP, NULL, PMIX_BOOL);
    /* and the requester's identity, naming it as well - the up-call has
     * no process argument */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_server_add_requester_proc(peer, &cd->info, &cd->ninfo);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* unpack the handler ID */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &refid, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto exit;
    }

    /* get the referenced handler */
    req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, refid);
    if (NULL == req) {
        /* already gone? */
        rc = PMIX_ERR_NOT_FOUND;
        goto exit;
    }
    /* only the peer that registered it may take it away; another peer
     * is answered as though it were not there. A peer's requests go when
     * it does */
    if (req->requestor != peer) {
        rc = PMIX_ERR_NOT_FOUND;
        goto exit;
    }

    /* Take the channel/proc combination off the request before it goes:
     * pmix_server_iof_fn_t is documented as "IF the PMIX_IOF_STOP is
     * included in the directives, then the local PMIx server is
     * requesting that the host RM remove the server from the distribution
     * list for the specified channel/proc combination" - and this caddy
     * was freshly allocated, so procs, nprocs and channels were all still
     * empty. The host was being asked to stop forwarding nothing, and
     * went on relaying that job's output to a server with no registration
     * left to match it, where every chunk fell into the IOF cache and
     * evicted a real one. The wire message carries no procs or channels
     * of its own (see the deregistration packer in src/common/pmix_iof.c),
     * so the request we just looked up is the only place they exist.
     * Copy rather than borrow: req is released on the next line, and
     * scaddes frees cd->procs unconditionally. */
    cd->channels = req->channels;
    /* The copies of the request that the jobs spawned under it inherited
     * (see clone_iof_reqs) carry the same requestor and remote_id. They
     * go with it, and the host is told to stop for their jobs too. */
    nprocs = (NULL == req->procs) ? 0 : req->nprocs;
    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        r = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (is_inherited_copy(r, req)) {
            nprocs += (NULL == r->procs) ? 0 : r->nprocs;
        }
    }
    if (0 < nprocs) {
        PMIX_PROC_CREATE(cd->procs, nprocs);
        if (NULL == cd->procs) {
            rc = PMIX_ERR_NOMEM;
            PMIX_ERROR_LOG(rc);
            goto exit;
        }
    }
    if (0 < req->nprocs && NULL != req->procs) {
        memcpy(cd->procs, req->procs, req->nprocs * sizeof(pmix_proc_t));
        cd->nprocs = req->nprocs;
    }
    for (i = 0; i < pmix_globals.iof_requests.size; i++) {
        r = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, i);
        if (!is_inherited_copy(r, req)) {
            continue;
        }
        for (m = 0; NULL != r->procs && m < r->nprocs; m++) {
            memcpy(&cd->procs[cd->nprocs], &r->procs[m], sizeof(pmix_proc_t));
            cd->nprocs++;
        }
        cd->channels |= r->channels;
        pmix_pointer_array_set_item(&pmix_globals.iof_requests, i, NULL);
        PMIX_RELEASE(r);
    }

    pmix_pointer_array_set_item(&pmix_globals.iof_requests, refid, NULL);
    PMIX_RELEASE(req);

    /* tell the server to stop */
    PMIX_HOST_UPCALL(rc, op, iof_pull, cbfunc, cd, cd->procs, cd->nprocs, cd->info, cd->ninfo,
                     cd->channels);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        /* the host did it atomically - send the response. In
         * this particular case, we can just use the cbfunc
         * ourselves as it will threadshift and guarantee
         * proper handling */
        cbfunc(PMIX_SUCCESS, cd);
        /* returning other than SUCCESS will cause the
         * switchyard to release the cd object */
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS == rc) {
        /* the host accepted the request and now owns cd - see the
         * matching note in pmix_server_iofreg */
        return PMIX_SUCCESS;
    }

exit:
    /* mirror pmix_server_iofreg: on an async SUCCESS the host owns cd and
     * releases it via the callback; on any error path here it was never
     * handed off, so release it (previously it leaked on every error). */
    PMIX_RELEASE(cd);
    return rc;
}

static void stdcbfunc(pmix_status_t status, void *cbdata)
{
    pmix_setup_caddy_t *cd = (pmix_setup_caddy_t *) cbdata;

    if (NULL != cd->opcbfunc) {
        cd->opcbfunc(status, cd->cbdata);
    }
    if (NULL != cd->procs) {
        PMIX_PROC_FREE(cd->procs, cd->nprocs);
    }
    if (NULL != cd->info) {
        PMIX_INFO_FREE(cd->info, cd->ninfo);
    }
    if (NULL != cd->bo) {
        PMIX_BYTE_OBJECT_FREE(cd->bo, 1);
    }
    PMIX_RELEASE(cd);
}

pmix_status_t pmix_server_iofstdin(pmix_peer_t *peer,
                                   pmix_buffer_t *buf,
                                   pmix_op_cbfunc_t cbfunc,
                                   void *cbdata)
{
    int32_t cnt;
    pmix_status_t rc;
    pmix_proc_t source;
    pmix_setup_caddy_t *cd;

    pmix_output_verbose(2, pmix_server_globals.iof_output,
                        "recvd stdin IOF data from tool %s",
                        PMIX_PEER_PRINT(peer));

    if (NULL == pmix_host_server.push_stdin) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    cd = PMIX_NEW(pmix_setup_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->opcbfunc = cbfunc;
    cd->cbdata = cbdata;

    /* remember that this peer feeds us stdin - it is who IOF flow
     * control has to reach if our host tells us to stop taking it */
    peer->stdin_producer = true;

    /* unpack the number of targets */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->nprocs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    /* screen the count before it sizes an allocation - see the note in
     * pmix_server_iof_handler */
    cnt = cd->nprocs;
    if (!pmix_bfrop_count_fits(buf, cd->nprocs, PMIX_PROC)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    if (0 < cd->nprocs) {
        PMIX_PROC_CREATE(cd->procs, cd->nprocs);
        if (NULL == cd->procs) {
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
        cnt = cd->nprocs;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->procs, &cnt, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
    }

    /* unpack the number of directives */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->ninfo, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    cnt = cd->ninfo;
    if (!pmix_bfrop_count_fits(buf, cd->ninfo, PMIX_INFO)) {
        rc = PMIX_ERR_BAD_PARAM;
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    if (0 < cd->ninfo) {
        PMIX_INFO_CREATE(cd->info, cd->ninfo);
        if (NULL == cd->info) {
            rc = PMIX_ERR_NOMEM;
            goto error;
        }
        /* we unpacked this array, so the caddy owns it - without the
         * flag the destructor leaves it behind on every error return
         * below, which is the only thing that frees it there */
        cd->copied = true;
        cnt = cd->ninfo;
        PMIX_BFROPS_UNPACK(rc, peer, buf, cd->info, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto error;
        }
    }

    /* unpack the data */
    PMIX_BYTE_OBJECT_CREATE(cd->bo, 1);
    if (NULL == cd->bo) {
        rc = PMIX_ERR_NOMEM;
        goto error;
    }
    /* the destructor frees the *bytes* only for the nbo objects it is
     * told about, so leaving this at zero would free the container and
     * leak the payload on every error return below. Note this is safe
     * only because the object is ours: PMIx_server_IOF_deliver parks a
     * borrowed one on this same member and detaches it instead */
    cd->nbo = 1;

    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, cd->bo, &cnt, PMIX_BYTE_OBJECT);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        /* it is okay for them to not send data */
        PMIX_BYTE_OBJECT_FREE(cd->bo, 1);
    } else if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }

    /* pass the requester's identity to the host - the array this makes
     * is ours as well, even when no directives were sent */
    rc = pmix_server_add_requester_id(peer, &cd->info, &cd->ninfo);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto error;
    }
    cd->copied = true;

    /* pass the data to the host */
    pmix_strncpy(source.nspace, peer->nptr->nspace, PMIX_MAX_NSLEN);
    source.rank = peer->info->pname.rank;
    PMIX_HOST_UPCALL(rc, op, push_stdin, stdcbfunc, cd, &source, cd->procs, cd->nprocs,
                     cd->info, cd->ninfo, cd->bo);
    if (PMIX_SUCCESS != rc) {
        if (PMIX_OPERATION_SUCCEEDED == rc) {
            /* the host completed atomically and will not call back - invoke
             * the callback ourselves (it sends the reply and releases cd)
             * and tell the switchyard we are done. Previously this path
             * leaked cd (its procs, info, and byte object). */
            stdcbfunc(PMIX_SUCCESS, cd);
            return PMIX_SUCCESS;
        }
        goto error;
    }
    return rc;

error:
    PMIX_RELEASE(cd);
    return rc;
}
