/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2014-2015 Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 * Copyright (c) 2014-2015 Artem Y. Polyakov <artpol84@gmail.com>.
 *                         All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016      IBM Corporation.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include "src/include/pmix_prefetch.h"
#include "include/pmix.h"

#include "src/include/pmix_socket_errno.h"
#include "src/include/pmix_stdint.h"
#include "src/include/pmix_types.h"

#include "src/include/pmix_globals.h"

#ifdef HAVE_STRING_H
#    include <string.h>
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
#include <event.h>

#include "src/class/pmix_list.h"
#include "src/client/pmix_client_ops.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/pnet/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_environ.h"

void PMIx_Fabric_construct(pmix_fabric_t *p)
{
    if (PMIX_UNLIKELY(NULL == p)) {
        return;
    }
    p->name = NULL;
    p->index = SIZE_MAX;
    p->info = NULL;
    p->ninfo = 0;
    p->module = NULL;
}

static void fcb(pmix_status_t status, pmix_info_t *info, size_t ninfo, void *cbdata,
                pmix_release_cbfunc_t release_fn, void *release_cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;
    size_t n;

    cb->status = status;
    if (PMIX_SUCCESS == status && 0 < ninfo) {
        /* an update refreshes a fabric that was already registered, so
         * discard whatever the previous round left in it - overwriting the
         * pointer orphaned that array */
        if (NULL != cb->fabric->info) {
            PMIX_INFO_FREE(cb->fabric->info, cb->fabric->ninfo);
            cb->fabric->info = NULL;
            cb->fabric->ninfo = 0;
        }
        PMIX_INFO_CREATE(cb->fabric->info, ninfo);
        if (PMIX_UNLIKELY(NULL == cb->fabric->info)) {
            /* the count is assigned only once there is an array to go
             * with it - the caller indexes info as far as ninfo says,
             * and a count standing in front of a NULL pointer is worse
             * than the empty answer it gets instead */
            cb->status = PMIX_ERR_NOMEM;
        } else {
            cb->fabric->ninfo = ninfo;
            for (n = 0; n < ninfo; n++) {
                PMIX_INFO_XFER(&cb->fabric->info[n], &info[n]);
            }
        }
    }
    if (NULL != release_fn) {
        release_fn(release_cbdata);
    }
    /* release the caller */
    if (NULL != cb->cbfunc.opfn) {
        cb->cbfunc.opfn(status, cb->cbdata);
        PMIX_RELEASE(cb);
    } else {
        PMIX_WAKEUP_THREAD(&cb->lock);
    }
}

static void frecv(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr, pmix_buffer_t *buf, void *cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;
    pmix_status_t rc;
    pmix_info_t *info;
    size_t ninfo;
    int32_t cnt;

    PMIX_HIDE_UNUSED_PARAMS(hdr);

    pmix_output_verbose(2, pmix_globals.debug_output, "pmix:fabric recv from server with %d bytes",
                        (int) buf->bytes_used);

    /* a zero-byte buffer indicates that this recv is being
     * completed due to a lost connection */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        rc = PMIX_ERR_UNREACH;
        goto complete;
    }

    /* unpack the status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cb->status, &cnt, PMIX_STATUS);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto complete;
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != cb->status)) {
        /* propagate the server's error to the completion below so a
         * non-blocking caller's callback is not told the op succeeded */
        rc = cb->status;
        goto complete;
    }

    /* discard anything a previous register/update left in the caller's
     * fabric object - what follows replaces it, and simply overwriting the
     * pointer orphaned the old array */
    if (NULL != cb->fabric->info) {
        PMIX_INFO_FREE(cb->fabric->info, cb->fabric->ninfo);
        cb->fabric->info = NULL;
    }
    cb->fabric->ninfo = 0;

    /* unpack any returned data. A server with nothing to add ends the
     * message here; that is not an error the caller should be told about,
     * since the server already reported the operation itself succeeded.
     *
     * The count goes into a local, not straight into the caller's fabric
     * object. It arrives off the wire, and everything below it used to
     * trust it: it sized the allocation, and it was consumed as the
     * int32_t the unpack takes - so a count that does not survive that
     * narrowing asked for a different number of elements than were
     * allocated. Worse, it was already written where the caller reads it,
     * so every failure below returned an error *and* left the caller
     * holding a count in front of a NULL or short array. Require the
     * round trip, the same screen the handlers in pmix_client.c and
     * src/server use, and publish nothing until it is filled. */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ninfo, &cnt, PMIX_SIZE);
    if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
        rc = PMIX_SUCCESS;
        goto complete;
    }
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        goto complete;
    }
    if (0 < ninfo) {
        cnt = (int32_t) ninfo;
        if (PMIX_UNLIKELY(!pmix_bfrop_count_fits(buf, ninfo, PMIX_INFO))) {
            PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
            rc = PMIX_ERR_BAD_PARAM;
            goto complete;
        }
        PMIX_INFO_CREATE(info, ninfo);
        if (PMIX_UNLIKELY(NULL == info)) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            rc = PMIX_ERR_NOMEM;
            goto complete;
        }
        PMIX_BFROPS_UNPACK(rc, peer, buf, info, &cnt, PMIX_INFO);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(info, ninfo);
            goto complete;
        }
        cb->fabric->info = info;
        cb->fabric->ninfo = ninfo;
    }

complete:
    pmix_output_verbose(2, pmix_globals.debug_output, "pmix:fabric recv from server releasing");
    /* rc is the authoritative outcome by this point - it carries the
     * server's own status when that was the failure, and our local one
     * (lost connection, bad reply) otherwise. Record it, because a
     * blocking caller reached us with its stack caddy as cbdata and no
     * callback, and reads cb->status rather than anything we pass along:
     * leaving it at the constructor's PMIX_SUCCESS reported a fabric
     * update that never happened as having succeeded. */
    cb->status = rc;
    /* release the caller */
    if (NULL != cb->cbfunc.opfn) {
        cb->cbfunc.opfn(rc, cb->cbdata);
        PMIX_RELEASE(cb);
    } else {
        PMIX_WAKEUP_THREAD(&cb->lock);
    }
}

static void mycbfunc(pmix_status_t status, void *cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;

    PMIX_ACQUIRE_OBJECT(cb);
    cb->status = status;
    PMIX_POST_OBJECT(cb);
    PMIX_WAKEUP_THREAD(&cb->lock);
    return;
}

PMIX_EXPORT pmix_status_t PMIx_Fabric_register(pmix_fabric_t *fabric,
                                               const pmix_info_t directives[], size_t ndirs)
{
    pmix_cb_t cb;
    pmix_status_t rc;

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:fabric register");

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Fabric_register"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object so we can be notified when
     * the non-blocking operation is complete */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.fabric = fabric;
    rc = PMIx_Fabric_register_nb(fabric, directives, ndirs, mycbfunc, &cb);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        PMIX_DESTRUCT(&cb);
        return PMIX_SUCCESS;
    } else if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        /* got an error */
        PMIX_DESTRUCT(&cb);
        return rc;
    }

    /* wait for the data to return */
    PMIX_WAIT_THREAD(&cb.lock);
    rc = cb.status;
    /* the fabric info was directly filled into the fabric object */
    PMIX_DESTRUCT(&cb);

    pmix_output_verbose(2, pmix_globals.debug_output, "pmix:fabric register completed");

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Fabric_register_nb(pmix_fabric_t *fabric,
                                                  const pmix_info_t directives[], size_t ndirs,
                                                  pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_cb_t *cb;
    pmix_status_t rc;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd = PMIX_FABRIC_REGISTER_CMD;

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    if (PMIX_UNLIKELY(NULL == fabric)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* When no callback is given, the caddy is expected to have been supplied
     * by the blocking wrapper as cbdata - that is the internal convention
     * these _nb entry points are built on. A user calling the public API with
     * both NULL has no way to learn the answer and would leave us
     * dereferencing a NULL caddy in the recv handler. */
    if (PMIX_UNLIKELY(NULL == cbfunc && NULL == cbdata)) {
        return PMIX_ERR_BAD_PARAM;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* if I am a scheduler or a server (but not a tool),
     * then I should be able to support this myself */
    if ((PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
         !PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) ||
        PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)) {
        rc = pmix_pnet.register_fabric(fabric, directives, ndirs, cbfunc, cbdata);
        return rc;
    }

    /* otherwise, I need to send it to
     * a daemon for processing */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    /* if we are a client, then relay this request to the server */
    msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(NULL == msg)) {
        /* PMIX_BFROPS_PACK reads the buffer's type before it does
         * anything else, so an unchecked failure here is a segfault */
        return PMIX_ERR_NOMEM;
    }
    /* pack the cmd */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* pack the directives */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &ndirs, 1, PMIX_SIZE);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    if (NULL != directives && 0 < ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, directives, ndirs, PMIX_INFO);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return rc;
        }
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    if (NULL != cbfunc) {
        cb = PMIX_NEW(pmix_cb_t);
        if (PMIX_UNLIKELY(NULL == cb)) {
            PMIX_RELEASE(msg);
            return PMIX_ERR_NOMEM;
        }
        cb->fabric = fabric;
        cb->cbfunc.opfn = cbfunc;
        cb->cbdata = cbdata;
    } else {
        cb = (pmix_cb_t *) cbdata;
    }

    /* push the message into our event base to send to the server */
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, frecv, (void *) cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(msg);
        if (NULL != cbfunc) {
            PMIX_RELEASE(cb);
        }
    }
    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Fabric_update(pmix_fabric_t *fabric)
{
    pmix_cb_t cb;
    pmix_status_t rc;

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    pmix_output_verbose(2, pmix_globals.debug_output,
                        "pmix:fabric update");

    /* what would release us runs on the progress thread, so waiting
     * for it from that thread waits for ourselves */
    if (PMIX_UNLIKELY(pmix_progress_thread_check_blocking("PMIx_Fabric_update"))) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    /* create a callback object so we can be notified when
     * the non-blocking operation is complete */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.fabric = fabric;
    rc = PMIx_Fabric_update_nb(fabric, NULL, &cb);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        /* the operation completed synchronously (e.g., we are the
         * scheduler and handled it ourselves); no callback will fire */
        PMIX_DESTRUCT(&cb);
        return PMIX_SUCCESS;
    } else if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_DESTRUCT(&cb);
        return rc;
    }

    /* wait for the data to return */
    PMIX_WAIT_THREAD(&cb.lock);
    rc = cb.status;
    /* the fabric info was directly filled into the fabric object */
    PMIX_DESTRUCT(&cb);

    pmix_output_verbose(2, pmix_globals.debug_output, "pmix:fabric update completed");

    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Fabric_update_nb(pmix_fabric_t *fabric, pmix_op_cbfunc_t cbfunc,
                                                void *cbdata)
{
    pmix_cb_t *cb;
    pmix_status_t rc;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd = PMIX_FABRIC_UPDATE_CMD;

    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    if (PMIX_UNLIKELY(NULL == fabric)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* see PMIx_Fabric_register_nb: a NULL cbfunc means "the caddy is in
     * cbdata", so both cannot be NULL */
    if (PMIX_UNLIKELY(NULL == cbfunc && NULL == cbdata)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* if I am a scheduler server, then I should be able
     * to support this myself */
    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)) {
        /* update_fabric is synchronous and takes no callback, so we must
         * bridge its result to the (non)blocking completion contract */
        rc = pmix_pnet.update_fabric(fabric);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
            /* error: no callback fires, caller sees the error return */
            return rc;
        }
        if (NULL != cbfunc) {
            /* async caller: deliver completion via the callback */
            cbfunc(PMIX_SUCCESS, cbdata);
            return PMIX_SUCCESS;
        }
        /* blocking caller: signal that we completed synchronously */
        return PMIX_OPERATION_SUCCEEDED;
    }

    if (PMIX_UNLIKELY(pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped))) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* otherwise, if we are a server, then see if we can pass
     * it up to our host so they can send it to the scheduler */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
        if (PMIX_UNLIKELY(NULL == pmix_host_server.fabric)) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        if (NULL != cbfunc) {
            cb = PMIX_NEW(pmix_cb_t);
            if (PMIX_UNLIKELY(NULL == cb)) {
                return PMIX_ERR_NOMEM;
            }
            cb->fabric = fabric;
            cb->cbfunc.opfn = cbfunc;
            cb->cbdata = cbdata;
        } else {
            cb = (pmix_cb_t *) cbdata;
        }
        cb->infocopy = true;
        PMIX_INFO_CREATE(cb->info, 1);
        if (PMIX_UNLIKELY(NULL == cb->info)) {
            /* the load below indexes this array, and the count is what
             * the destructor walks - neither may be set without it */
            if (NULL != cbfunc) {
                PMIX_RELEASE(cb);
            }
            return PMIX_ERR_NOMEM;
        }
        cb->ninfo = 1;
        PMIX_INFO_LOAD(&cb->info[0], PMIX_FABRIC_INDEX, &fabric->index, PMIX_SIZE);
        PMIX_HOST_UPCALL(rc, info, fabric, fcb, cb, &pmix_globals.myid,
                         PMIX_FABRIC_UPDATE_INFO, cb->info, 1);
        if (PMIX_UNLIKELY(PMIX_SUCCESS != rc) && NULL != cbfunc) {
            PMIX_RELEASE(cb);
        }
        return rc;
    }

    /* finally, if I am a tool or client, then I need to send it to
     * a daemon for processing */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.connected))) {
        return PMIX_ERR_UNREACH;
    }

    /* if we are a client, then relay this request to the server */
    msg = PMIX_NEW(pmix_buffer_t);
    if (PMIX_UNLIKELY(NULL == msg)) {
        /* PMIX_BFROPS_PACK reads the buffer's type before it does
         * anything else, so an unchecked failure here is a segfault */
        return PMIX_ERR_NOMEM;
    }
    /* pack the cmd */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* pack the fabric index */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &fabric->index, 1, PMIX_SIZE);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* create a callback object as we need to pass it to the
     * recv routine so we know which callback to use when
     * the return message is recvd */
    if (NULL != cbfunc) {
        cb = PMIX_NEW(pmix_cb_t);
        if (PMIX_UNLIKELY(NULL == cb)) {
            PMIX_RELEASE(msg);
            return PMIX_ERR_NOMEM;
        }
        cb->fabric = fabric;
        cb->cbfunc.opfn = cbfunc;
        cb->cbdata = cbdata;
    } else {
        cb = (pmix_cb_t *) cbdata;
    }

    /* push the message into our event base to send to the server */
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, frecv, (void *) cb);
    if (PMIX_UNLIKELY(PMIX_SUCCESS != rc)) {
        PMIX_RELEASE(msg);
        if (NULL != cbfunc) {
            PMIX_RELEASE(cb);
        }
    }
    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Fabric_deregister(pmix_fabric_t *fabric)
{
    pmix_status_t rc;

    rc = PMIx_Fabric_deregister_nb(fabric, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    return rc;
}

PMIX_EXPORT pmix_status_t PMIx_Fabric_deregister_nb(pmix_fabric_t *fabric, pmix_op_cbfunc_t cbfunc,
                                                    void *cbdata)
{
    pmix_status_t rc;

    PMIX_HIDE_UNUSED_PARAMS(cbfunc, cbdata);

    /* every sibling in this file gates on this, and this one must too:
     * PMIX_PEER_IS_SCHEDULER below dereferences pmix_globals.mypeer, which
     * does not exist until the library has been initialized */
    if (PMIX_UNLIKELY(!pmix_atomic_check_bool(&pmix_globals.initialized))) {
        return PMIX_ERR_INIT;
    }

    if (PMIX_UNLIKELY(NULL == fabric)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* if I am a scheduler server, then I should be able
     * to support this myself */
    if (PMIX_PEER_IS_SCHEDULER(pmix_globals.mypeer)) {
        rc = pmix_pnet.deregister_fabric(fabric);
        if (PMIX_SUCCESS == rc) {
            rc = PMIX_OPERATION_SUCCEEDED;
        }
        return rc;
    }

    /* otherwise, just remove any storage in it */
    if (NULL != fabric->info) {
        PMIX_INFO_FREE(fabric->info, fabric->ninfo);
        /* the caller's object outlives this call, so leave it in the same
         * state PMIx_Fabric_construct would - otherwise a second deregister
         * (or a destructor) frees the array again */
        fabric->info = NULL;
        fabric->ninfo = 0;
    }

    return PMIX_OPERATION_SUCCEEDED;
}
