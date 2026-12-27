/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2014-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2016-2021 IBM Corporation.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
#include "src/include/pmix_config.h"

#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#else
#    ifdef HAVE_SYS_FCNTL_H
#        include <sys/fcntl.h>
#    endif
#endif
#include <ctype.h>
#include <errno.h>

#include "src/include/pmix_socket_errno.h"
#include "src/include/pmix_stdint.h"

#include "include/pmix.h"
#include "pmix_common.h"
#include "include/pmix_server.h"

#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/gds.h"
#include "src/common/pmix_pfexec.h"
#include "src/mca/ptl/ptl.h"
#include "src/mca/ptl/base/base.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/threads/pmix_threads.h"
#include "src/common/pmix_iof_writer.h"
#include "src/util/pmix_runas.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_basename.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_printf.h"

#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"

/* the pending-output cache and the write path it feeds are defined far
 * below, but pmix_iof_finalize() drains the one and the drain calls the
 * other - see the comments at their definitions */
static pmix_status_t write_output(const pmix_proc_t *name,
                                  pmix_iof_channel_t stream,
                                  const pmix_byte_object_t *bo,
                                  bool may_hold, bool terminal);
static void release_pending(const char *nspace);

static void myregcbfunc(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                        pmix_buffer_t *buf, void *cbdata)
{
    pmix_iof_req_t *req = (pmix_iof_req_t *) cbdata;
    int32_t m;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(hdr);

    PMIX_ACQUIRE_OBJECT(req);

    /* a zero-byte buffer indicates that this recv is being completed
     * due to a lost connection - say so, rather than reporting the
     * unpack failure that reading an empty buffer produces */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        req->status = PMIX_ERR_COMM_FAILURE;
        goto report;
    }

    /* unpack the return status */
    m = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &req->status, &m, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        /* Ignore short buffer/premature connection disconnect */
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
            req->status = PMIX_SUCCESS;
        } else {
            req->status = rc;
        }
    }

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "pmix:iof_register returned status %s",
                        PMIx_Error_string(req->status));

    if (PMIX_SUCCESS == req->status) {
        /* get the reference ID */
        m = 1;
        PMIX_BFROPS_UNPACK(rc, peer, buf, &req->remote_id, &m, PMIX_SIZE);
        if (PMIX_SUCCESS != rc) {
            req->status = rc;
        }
    }

report:
    if (PMIX_SUCCESS != req->status) {
        /* the registration did not take, so it must not be left in our
         * array where it would go on matching incoming IO. myreg's own
         * error paths do the same, and leave the release to whichever
         * side owns the request from here */
        pmix_pointer_array_set_item(&pmix_globals.iof_requests, req->local_id, NULL);
        if (NULL != req->regcbfunc) {
            req->regcbfunc(req->status, req->local_id, req->cbdata);
            PMIX_RELEASE(req);
        } else {
            PMIX_WAKEUP_THREAD(&req->lock);
        }
        return;
    }

    if (NULL == req->regcbfunc) {
        PMIX_WAKEUP_THREAD(&req->lock);
    } else {
        req->regcbfunc(req->status, req->local_id, req->cbdata);
    }
    return;
}

static void myreg(int sd, short args, void *cbdata)
{
    pmix_iof_req_t *req = (pmix_iof_req_t *) cbdata;
    pmix_cmd_t cmd = PMIX_IOF_PULL_CMD;
    pmix_buffer_t *msg = NULL;
    pmix_status_t rc;
    int idx;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    // store the request
    idx = pmix_pointer_array_add(&pmix_globals.iof_requests, req);
    if (0 > idx) {
        /* the array could not be grown, so the request was never stored -
         * there is no local id to hand back and nothing to remove. The
         * negative return must not be passed off as one: it lands in a
         * size_t, goes on the wire to the server as a huge value, and is
         * reported to the caller as the handle of a live registration */
        req->local_id = SIZE_MAX;
        req->status = PMIX_ERR_NOMEM;
        if (NULL != req->regcbfunc) {
            req->regcbfunc(req->status, req->local_id, req->cbdata);
            PMIX_RELEASE(req);
        } else {
            PMIX_WAKEUP_THREAD(&req->lock);
        }
        return;
    }
    req->local_id = (size_t) idx;
    req->status = PMIX_SUCCESS;

    if (NULL != req->requestor) {
        // local request as we are a server
        /* if there is a registration callback function, call it */
        if (NULL != req->regcbfunc) {
            req->regcbfunc(req->status, req->local_id, req->cbdata);
        } else {
            PMIX_WAKEUP_THREAD(&req->lock);
        }
        return;
    }

    /* setup the registration cmd for the server */
    msg = PMIX_NEW(pmix_buffer_t);
    if (NULL == msg) {
        pmix_pointer_array_set_item(&pmix_globals.iof_requests, req->local_id, NULL);
        req->status = PMIX_ERR_NOMEM;
        if (NULL != req->regcbfunc) {
            req->regcbfunc(req->status, req->local_id, req->cbdata);
            PMIX_RELEASE(req);
        } else {
            PMIX_WAKEUP_THREAD(&req->lock);
        }
        return;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &req->nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    if (0 < req->nprocs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, req->procs, req->nprocs, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &req->ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    if (0 < req->ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, req->directives, req->ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &req->channels, 1, PMIX_IOF_CHANNEL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &req->local_id, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "pmix:iof:PULL sending request to server");
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, myregcbfunc, (void *) req);
    if (PMIX_SUCCESS == rc) {
        return;
    }

cleanup:
    // handle an error
    if (NULL != msg) {
        PMIX_RELEASE(msg);
    }
    pmix_pointer_array_set_item(&pmix_globals.iof_requests, req->local_id, NULL);
    req->status = rc;
    if (NULL != req->regcbfunc) {
        req->regcbfunc(req->status, req->local_id, req->cbdata);
        PMIX_RELEASE(req);
    } else {
        PMIX_WAKEUP_THREAD(&req->lock);
    }
    return;

}

PMIX_EXPORT pmix_status_t PMIx_IOF_pull(const pmix_proc_t procs[], size_t nprocs,
                                        const pmix_info_t directives[], size_t ndirs,
                                        pmix_iof_channel_t channel, pmix_iof_cbfunc_t cbfunc,
                                        pmix_hdlr_reg_cbfunc_t regcbfunc, void *regcbdata)
{
    pmix_iof_req_t *req;

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "pmix:iof:PULL");

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* we don't allow stdin to flow thru this path */
    if (PMIX_FWD_STDIN_CHANNEL & channel) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* the sources are copied wholesale below, so there has to be an
     * array to copy from */
    if (0 == nprocs || NULL == procs) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* the blocking form posts to the progress thread and then waits on
     * it, so calling it FROM that thread - from an event handler, or
     * from the IOF delivery callback itself - is waiting for ourselves,
     * and the progress thread never runs again. Say so instead, exactly
     * as the server-side IOF entry points do */
    if (NULL == regcbfunc && pmix_progress_thread_check_blocking("PMIx_IOF_pull")) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    req = PMIX_NEW(pmix_iof_req_t);
    if (NULL == req) {
        return PMIX_ERR_NOMEM;
    }

    /* if I am my own active server, then just register
     * the request */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        pmix_client_globals.myserver == pmix_globals.mypeer) {
        // identify ourselves as the requestor
        PMIX_RETAIN(pmix_globals.mypeer);
        req->requestor = pmix_globals.mypeer;
    } else {
        // this is going to have to be sent to the server -
        // if we aren't connected, don't attempt to send
        if (!pmix_atomic_check_bool(&pmix_globals.connected)) {
            PMIX_RELEASE(req);
            return PMIX_ERR_UNREACH;
        }
    }

    // need to threadshift this for processing
    req->nprocs = nprocs;
    PMIX_PROC_CREATE(req->procs, req->nprocs);
    if (NULL == req->procs) {
        req->nprocs = 0;
        PMIX_RELEASE(req);
        return PMIX_ERR_NOMEM;
    }
    memcpy(req->procs, procs, nprocs * sizeof(pmix_proc_t));
    req->channels = channel;
    req->directives = (pmix_info_t*)directives;
    req->ndirs = ndirs;
    req->cbfunc = cbfunc;
    req->regcbfunc = regcbfunc;
    req->cbdata = regcbdata;
    PMIX_THREADSHIFT(req, myreg);
    if (NULL == regcbfunc) {
        // blocking call, so wait here
        pmix_status_t status;
        PMIX_WAIT_THREAD(&req->lock);
        if (PMIX_SUCCESS == req->status) {
            /* The blocking form has nowhere else to put the handle
             * PMIx_IOF_deregister needs: the registration id reaches a
             * non-blocking caller through regcbfunc, and the NULL
             * regcbfunc is what selected this form. So, as
             * PMIx_Register_event_handler does, a non-negative return is
             * the id and a negative one is an error - which is what
             * pmix_tool.h has always documented. It used to answer
             * PMIX_OPERATION_SUCCEEDED, a negative value that reads as
             * an error to exactly the check that contract implies, and
             * left the registration impossible to remove. The id is the
             * index of a pointer-array slot, so it fits. */
            return (pmix_status_t) req->local_id;
        } else {
            // the request failed and myreg removed it from the
            // iof_requests array without releasing it (the blocking
            // path only wakes us), so release it here to avoid a leak
            status = req->status;
            PMIX_RELEASE(req);
            return status;
        }
    }
    return PMIX_SUCCESS;
}

static void deregcbfunc(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                        pmix_buffer_t *buf, void *cbdata)
{
    pmix_shift_caddy_t *cd = (pmix_shift_caddy_t*)cbdata;
    int32_t m;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(hdr);

    PMIX_ACQUIRE_OBJECT(cd);

    /* a zero-byte buffer indicates that this recv is being completed
     * due to a lost connection - the local removal already happened in
     * mydereg, but say what actually became of the request */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        cd->status = PMIX_ERR_COMM_FAILURE;
        goto report;
    }

    /* unpack the return status */
    m = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &cd->status, &m, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        /* Ignore short buffer/premature connection disconnect */
        if (PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER == rc) {
            cd->status = PMIX_SUCCESS;
        } else {
            cd->status = rc;
        }
    }

report:

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "pmix:iof_deregister returned status %s",
                        PMIx_Error_string(cd->status));

    if (NULL == cd->cbfunc.opcbfn) {
        // release the blocking call
        PMIX_WAKEUP_THREAD(&cd->lock);
        return;
    }

    // give them their callback
    cd->cbfunc.opcbfn(cd->status, cd->cbdata);
    PMIX_RELEASE(cd);
}

static void mydereg(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *cd = (pmix_shift_caddy_t*)cbdata;
    pmix_cmd_t cmd = PMIX_IOF_DEREG_CMD;
    pmix_buffer_t *msg = NULL;
    pmix_status_t rc;
    pmix_iof_req_t *req;
    size_t remote_id;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    req = (pmix_iof_req_t *) pmix_pointer_array_get_item(&pmix_globals.iof_requests, cd->ncodes);
    if (NULL == req) {
        /* bad value */
        rc = PMIX_ERR_BAD_PARAM;
        goto cleanup;
    }
    remote_id = req->remote_id;
    pmix_pointer_array_set_item(&pmix_globals.iof_requests, cd->ncodes, NULL);
    PMIX_RELEASE(req);


    /* setup the deregistration cmd */
    msg = PMIX_NEW(pmix_buffer_t);
    if (NULL == msg) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cd->ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }
    if (0 < cd->ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, cd->directives, cd->ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            goto cleanup;
        }
    }

    /* pack the remote handler ID */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &remote_id, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        goto cleanup;
    }

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "pmix:iof_dereg sending to server");
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, deregcbfunc, (void *) cd);
    if (PMIX_SUCCESS == rc) {
        return;
    }

cleanup:
    // handle an error
    if (NULL != msg) {
        PMIX_RELEASE(msg);
    }
    if (NULL != cd->cbfunc.opcbfn) {
        cd->cbfunc.opcbfn(rc, cd->cbdata);
        PMIX_RELEASE(cd);
    } else {
        cd->status = rc;
        PMIX_WAKEUP_THREAD(&cd->lock);
    }
}

PMIX_EXPORT pmix_status_t PMIx_IOF_deregister(size_t iofhdlr, const pmix_info_t directives[],
                                              size_t ndirs, pmix_op_cbfunc_t cbfunc, void *cbdata)
{
    pmix_shift_caddy_t *cd;
    pmix_status_t rc = PMIX_SUCCESS;

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "pmix:iof_deregister");

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* if we are a server, we cannot do this */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    /* if we aren't connected, don't attempt to send */
    if (!pmix_atomic_check_bool(&pmix_globals.connected)) {
        return PMIX_ERR_UNREACH;
    }

    /* see the note on PMIx_IOF_pull - a tool that decides it has seen
     * enough output and deregisters from inside its own IOF callback is
     * calling this from the progress thread */
    if (NULL == cbfunc && pmix_progress_thread_check_blocking("PMIx_IOF_deregister")) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    // need to threadshift to access global data
    cd = PMIX_NEW(pmix_shift_caddy_t);
    if (NULL == cd) {
        return PMIX_ERR_NOMEM;
    }
    cd->ncodes = iofhdlr;
    cd->directives = (pmix_info_t*)directives;
    cd->ndirs = ndirs;
    cd->cbfunc.opcbfn = cbfunc;
    cd->cbdata = cbdata;
    PMIX_THREADSHIFT(cd, mydereg);
    if (NULL == cbfunc) {
        // blocking call
        PMIX_WAIT_THREAD(&cd->lock);
        rc = cd->status;
        PMIX_RELEASE(cd);
    }

    return rc;
}

/* The read event on our own stdin, and the timer that re-arms it.
 *
 * When our stdin is a terminal we must not read it while we are in the
 * background: the read would raise SIGTTIN and stop the process. So the
 * read event is disarmed whenever pmix_iof_stdin_check() says the
 * terminal's foreground process group is not ours, and something has to
 * notice when we get it back. That something used to be a SIGCONT
 * handler; it is now this timer, armed only while we are suspended for
 * that reason. See stdin_resume_arm() for why. */
static pmix_event_t stdin_resume_ev;
static bool stdin_resume_active = false;
static int stdin_resume_delay = 0;
static pmix_iof_read_event_t *stdinev_global = NULL;
static void stdin_resume_arm(void);
static void stdin_resume_cancel(void);

/* Give back what the stdin machinery here holds process-wide.
 *
 * Both of these live for the life of the library rather than of a
 * request, so nothing else ever released them. The read event was simply
 * leaked; worse, a second PMIx_Init would build another one over the top
 * of the pointer while the first still named an event registered on the
 * base the previous cycle tore down - which anything reaching
 * stdinev_global in between (a flow-control request, say) would walk.
 *
 * Called from pmix_rte_finalize, which runs it while the event base is
 * still standing - deleting these afterwards would be the very
 * use-after-free it exists to prevent.
 */
void pmix_iof_finalize(void)
{
    stdin_resume_cancel();
    if (NULL != stdinev_global) {
        PMIX_RELEASE(stdinev_global);
        stdinev_global = NULL;
    }
    /* Anything still being held for a spawn reply is never going to get
     * one now. Write it with whatever we have rather than dropping it,
     * the way pmix_iof_flush_residuals() does at server finalize - and
     * with the same caveat, that the progress thread is already paused
     * by the time we get here, so this is best effort. It is normally
     * empty: pmix_iof_spawn_end() drains the cache when the last spawn
     * is answered, and a lost connection completes that reply too. */
    release_pending(NULL);
    PMIX_LIST_DESTRUCT(&pmix_globals.iof_pending);
    pmix_globals.iof_pending_bytes = 0;
}

/* Start reading our own stdin into stdinev_global, arming the
 * foreground poll when we are looking at a terminal we do not currently
 * own.
 *
 * Both of the roles that forward their own stdin come through here:
 * PMIx_IOF_push with PMIX_IOF_PUSH_STDIN, and a tool told PMIX_FWD_STDIN
 * at init. They used to keep a copy each and the copies drifted - the
 * tool's never armed the background check at all (so a backgrounded tool
 * never resumed reading), never gave its read event back, and kept it in a
 * file-scope struct of its own that pmix_iof_flow_control cannot see, so
 * nothing could suspend a tool's stdin. Sharing stdinev_global also
 * enforces the thing that matters in its own right: one read event per
 * descriptor. Two of them on fd 0 steal bytes from each other.
 */
pmix_status_t pmix_iof_setup_stdin_read(int fd, pmix_proc_t procs[], size_t nprocs,
                                        pmix_info_t directives[], size_t ndirs)
{
    int flags;

    if (NULL != stdinev_global) {
        /* we are already reading it - see above */
        return PMIX_SUCCESS;
    }
    pmix_globals.pushstdin = true;

    /* We don't want to set nonblocking on our
     * stdio stream.  If we do so, we set the file descriptor to
     * non-blocking for everyone that has that file descriptor, which
     * includes everyone else in our shell pipeline chain.  (See
     * http://lists.freebsd.org/pipermail/freebsd-hackers/2005-January/009742.html).
     * This causes things like "prun -np 1 big_app | cat" to lose
     * output, because cat's stdout is then ALSO non-blocking and cat
     * isn't built to deal with that case (same with almost all other
     * unix text utils).
     */
    if (0 != fd) {
        if (0 > (flags = fcntl(fd, F_GETFL, 0))) {
            pmix_output(pmix_client_globals.iof_output,
                        "[%s:%d]: fcntl(F_GETFL) failed with errno=%d\n",
                        __FILE__, __LINE__, errno);
        } else {
            flags |= O_NONBLOCK;
            if (0 != fcntl(fd, F_SETFL, flags)) {
                pmix_output(pmix_client_globals.iof_output,
                            "[%s:%d]: fcntl(F_SETFL) failed with errno=%d\n",
                            __FILE__, __LINE__, errno);
            }
        }
    }

    if (isatty(fd)) {
        /* We should avoid trying to read from stdin if we have a
         * terminal, but are backgrounded - the read would raise SIGTTIN.
         * If the filedescriptor is not a tty, don't worry about it and
         * always stay connected.
         *
         * setup a read event to read stdin, but don't activate it yet. The
         * dst_name indicates who should receive the stdin. If that recipient
         * doesn't do a corresponding pull, however, then the stdin will
         * be dropped upon receipt at the local daemon
         */
        PMIX_IOF_READ_EVENT(&stdinev_global, procs, nprocs, directives, ndirs, fd,
                            pmix_iof_read_local_handler, false);

        /* check to see if we want the stdin read event to be
         * active - we will always at least define the event,
         * but may delay its activation until we have the terminal
         */
        if (pmix_iof_stdin_check(fd)) {
            PMIX_IOF_READ_ACTIVATE(stdinev_global);
        } else {
            stdin_resume_arm();
        }
    } else {
        /* if we are not looking at a tty, just setup a read event
         * and activate it
         */
        PMIX_IOF_READ_EVENT(&stdinev_global, procs, nprocs, directives, ndirs, fd,
                            pmix_iof_read_local_handler, true);
    }
    return PMIX_SUCCESS;
}

static void stdincbfunc(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                        pmix_buffer_t *buf, void *cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;
    int cnt;
    pmix_status_t rc, status;
    PMIX_HIDE_UNUSED_PARAMS(hdr);

    /* a zero-byte buffer indicates that this recv is being
     * completed due to a lost connection */
    if (PMIX_BUFFER_IS_EMPTY(buf)) {
        /* release the caller */
        if (NULL != cb->cbfunc.opfn) {
            cb->cbfunc.opfn(PMIX_ERR_COMM_FAILURE, cb->cbdata);
            PMIX_RELEASE(cb);
        } else {
            PMIX_WAKEUP_THREAD(&cb->lock);
        }
        return;
    }

    /* unpack the status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &status, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        status = rc;
    }
    if (NULL != cb->cbfunc.opfn) {
        cb->cbfunc.opfn(status, cb->cbdata);
        PMIX_RELEASE(cb);
    } else {
        cb->status = status;
        PMIX_WAKEUP_THREAD(&cb->lock);
    }
}

static void mysrvrcbfunc(pmix_status_t status, void *cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t *) cbdata;

    if (NULL != cb->cbfunc.opfn) {
        cb->cbfunc.opfn(status, cb->cbdata);
        PMIX_RELEASE(cb);
    } else {
        cb->status = status;
        PMIX_WAKEUP_THREAD(&cb->lock);
    }
}

static void exec_push(int sd, short args, void *cbdata)
{
    pmix_cb_t *cb = (pmix_cb_t*)cbdata;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd = PMIX_IOF_PUSH_CMD;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n;
    bool begincollecting, stopcollecting;
    int fd = fileno(stdin);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (NULL == cb->bo) {
        /* check the directives */
        for (n = 0; n < cb->ndirs; n++) {
            if (PMIX_CHECK_KEY(&cb->directives[n], PMIX_IOF_PUSH_STDIN)) {
                /* we are to start collecting our stdin and pushing
                 * it to the specified targets */
                begincollecting = PMIX_INFO_TRUE(&cb->directives[n]);
                if (begincollecting) {
                    /* add these targets to our list */
                    if (!pmix_globals.pushstdin) {
                        /* not already collecting, so start */
                        pmix_iof_setup_stdin_read(fd, cb->procs, cb->nprocs,
                                                  cb->directives, cb->ndirs);
                    }
                } else {
                    if (pmix_globals.pushstdin) {
                        /* remove these targets from the list of
                         * recipients - if the list is then empty,
                         * stop collecting. If the targets param
                         * is NULL, then remove all targets and stop.
                         * Flush any cached input before calling
                         * the cbfunc */
                    }
                }
            } else if (PMIX_CHECK_KEY(&cb->directives[n], PMIX_IOF_COMPLETE)) {
                /* if we are collecting our stdin for the specified
                 * targets, then stop - a NULL for targets indicates
                 * stop for everyone. Flush any remaining cached input
                 * before calling the cbfunc */
                stopcollecting = PMIX_INFO_TRUE(&cb->directives[n]);
                if (stopcollecting) {
                    if (pmix_globals.pushstdin) {
                        /* remove these targets from the list of
                         * recipients - if the list is then empty,
                         * stop collecting */
                    }
                }
            }
        }
        if (NULL != cb->cbfunc.opfn) {
            cb->cbfunc.opfn(PMIX_SUCCESS, cb->cbdata);
            PMIX_RELEASE(cb);
        } else {
            cb->status = PMIX_SUCCESS;
            PMIX_WAKEUP_THREAD(&cb->lock);
        }
        return;
    }

    /* if we are a server and not a launcher, just pass the data up to our host */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) &&
        !PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        if (NULL == pmix_host_server.push_stdin) {
            rc = PMIX_ERR_NOT_SUPPORTED;
        } else {
            PMIX_HOST_UPCALL(rc, op, push_stdin, mysrvrcbfunc, cb, &pmix_globals.myid,
                             cb->procs, cb->nprocs, cb->directives, cb->ndirs, cb->bo);
        }
        if (PMIX_SUCCESS != rc) {
            if (NULL != cb->cbfunc.opfn) {
                cb->cbfunc.opfn(rc, cb->cbdata);
                PMIX_RELEASE(cb);
            } else {
                cb->status = rc;
                PMIX_WAKEUP_THREAD(&cb->lock);
            }
        }
        return;
    }

    /* if we are not a server, then we send the provided
     * data to our server for processing */
    if (!pmix_atomic_check_bool(&pmix_globals.connected)) {
        rc = PMIX_ERR_UNREACH;
        goto reply;
    }

    msg = PMIX_NEW(pmix_buffer_t);
    if (NULL == msg) {
        rc = PMIX_ERR_NOMEM;
        goto reply;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        goto reply;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cb->nprocs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        goto reply;
    }
    if (0 < cb->nprocs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, cb->procs, cb->nprocs, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            goto reply;
        }
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cb->ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        goto reply;
    }
    if (0 < cb->ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, cb->directives, cb->ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            goto reply;
        }
    }
    if (NULL != cb->bo) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, cb->bo, 1, PMIX_BYTE_OBJECT);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            goto reply;
        }
    }

    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, stdincbfunc, cb);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        goto reply;
    }
    return;

reply:
    if (NULL != cb->cbfunc.opfn) {
        cb->cbfunc.opfn(rc, cb->cbdata);
    } else {
        cb->status = rc;
        PMIX_WAKEUP_THREAD(&cb->lock);
        return;
    }
    PMIX_RELEASE(cb);
    return;

}

PMIX_EXPORT pmix_status_t PMIx_IOF_push(const pmix_proc_t targets[], size_t ntargets, pmix_byte_object_t *bo,
                            const pmix_info_t directives[], size_t ndirs, pmix_op_cbfunc_t cbfunc,
                            void *cbdata)
{
    pmix_cb_t *cb;
    pmix_status_t rc;

    if (!pmix_atomic_check_bool(&pmix_globals.initialized)) {
        return PMIX_ERR_INIT;
    }

    if (pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* see the note on PMIx_IOF_pull */
    if (NULL == cbfunc && pmix_progress_thread_check_blocking("PMIx_IOF_push")) {
        return PMIX_ERR_WOULD_BLOCK;
    }

    // need to threadshift this request to process it since it accesses
    // global structures
    cb = PMIX_NEW(pmix_cb_t);
    if (NULL == cb) {
        return PMIX_ERR_NOMEM;
    }
    cb->procs = (pmix_proc_t*)targets;
    cb->nprocs = ntargets;
    cb->bo = bo;
    cb->directives = (pmix_info_t*)directives;
    cb->ndirs = ndirs;
    cb->cbfunc.opfn = cbfunc;
    cb->cbdata = cbdata;
    PMIX_THREADSHIFT(cb, exec_push);
    if (NULL == cbfunc) {
        PMIX_WAIT_THREAD(&cb->lock);
        rc = cb->status;
        PMIX_RELEASE(cb);
        return rc;
    } else {
        // the implementation will callback the cbfunc with the answer
        return PMIX_SUCCESS;
    }

}

/*
 * Grow the accumulated name, replacing it with the formatted result and
 * releasing the old buffer. The format is expected to lead with a "%s" fed
 * by the current *out - i.e. it appends. On allocation failure the
 * accumulator is freed and set to NULL, so a caller need only test the
 * return value to know it owns nothing.
 */
static bool append_to_pattern(char **out, const char *fmt, ...)
__pmix_attribute_format__(__printf__, 2, 3);

static bool append_to_pattern(char **out, const char *fmt, ...)
{
    char *tmp = NULL;
    va_list ap;

    va_start(ap, fmt);
    /* pmix_vasprintf guarantees tmp is NULL on error */
    pmix_vasprintf(&tmp, fmt, ap);
    va_end(ap);

    free(*out);
    *out = tmp;
    return (NULL != tmp);
}

/*
 * Expand the '%' conversions in an output-file pattern - see the contract
 * on pmix_iof_check_pattern/pmix_iof_expand_pattern in pmix_iof.h.
 *
 * Both entry points share this one walker so a pattern can never be
 * accepted by the check and then rejected (or, worse, expanded differently)
 * when the file is actually opened. With expand == false it only validates,
 * which is why nspace/rank/numdigs may be absent in that mode.
 */
static pmix_status_t process_pattern(const char *pattern, bool expand,
                                     const char *nspace, pmix_rank_t rank,
                                     int numdigs, const char *hostname,
                                     const char *suffix,
                                     char **result, char **bad)
{
    const char *p;
    char *out = NULL;
    char conv[3];

    if (NULL != bad) {
        *bad = NULL;
    }
    if (NULL != result) {
        *result = NULL;
    }
    if (NULL == pattern) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* validation mode has no answer to hand back, but expansion does -
     * refuse rather than expand a name into nowhere */
    if (expand && NULL == result) {
        return PMIX_ERR_BAD_PARAM;
    }

    if (expand) {
        out = strdup("");
        if (NULL == out) {
            return PMIX_ERR_NOMEM;
        }
    }

    for (p = pattern; '\0' != *p; ++p) {
        if ('%' != *p) {
            if (expand) {
                if (!append_to_pattern(&out, "%s%c", out, *p)) {
                    return PMIX_ERR_NOMEM;
                }
            }
            continue;
        }
        ++p;
        switch (*p) {
            case 'n':
                if (expand) {
                    if (!append_to_pattern(&out, "%s%s", out,
                                           (NULL == nspace) ? "" : nspace)) {
                        return PMIX_ERR_NOMEM;
                    }
                }
                break;
            case 'r':
                if (expand) {
                    if (!append_to_pattern(&out, "%s%u", out, rank)) {
                        return PMIX_ERR_NOMEM;
                    }
                }
                break;
            case 'R':
                if (expand) {
                    if (!append_to_pattern(&out, "%s%0*u", out, numdigs, rank)) {
                        return PMIX_ERR_NOMEM;
                    }
                }
                break;
            case 'h':
                if (expand) {
                    if (!append_to_pattern(&out, "%s%s", out,
                                           (NULL == hostname) ? "" : hostname)) {
                        return PMIX_ERR_NOMEM;
                    }
                }
                break;
            case '%':
                if (expand) {
                    if (!append_to_pattern(&out, "%s%%", out)) {
                        return PMIX_ERR_NOMEM;
                    }
                }
                break;
            default:
                /* a trailing '%' leaves *p at the terminator - report the
                 * bare '%' rather than reading past the end of the string */
                conv[0] = '%';
                conv[1] = *p;
                conv[2] = '\0';
                if ('\0' == *p) {
                    conv[1] = '\0';
                }
                if (NULL != bad) {
                    *bad = strdup(conv);
                }
                if (NULL != out) {
                    free(out);
                }
                return PMIX_ERR_BAD_PARAM;
        }
    }

    if (expand) {
        if (NULL != suffix) {
            if (!append_to_pattern(&out, "%s%s", out, suffix)) {
                return PMIX_ERR_NOMEM;
            }
        }
        *result = out;
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_iof_check_pattern(const char *pattern, char **bad)
{
    return process_pattern(pattern, false, NULL, 0, 0, NULL, NULL, NULL, bad);
}

pmix_status_t pmix_iof_expand_pattern(const char *pattern, const char *nspace,
                                      pmix_rank_t rank, int numdigs,
                                      const char *hostname, const char *suffix,
                                      char **result)
{
    return process_pattern(pattern, true, nspace, rank, numdigs, hostname, suffix, result, NULL);
}

/* Where the caller's own text ends in an output pattern.
 *
 * process_pattern() copies everything that is not a conversion verbatim,
 * separators included, so "%h/%n/rank-%R" has PMIx composing two whole
 * directory levels out of the hostname and the namespace. Those are
 * names this library produces, and they have to be created one at a time
 * against the descriptor of their parent rather than handed to the
 * kernel as one string - only the last component of such a string is
 * ever checked, so a symlink at any level above it would put the output
 * somewhere the caller never named.
 *
 * The dividing line is the last separator that appears before the first
 * conversion: everything up to it is literal text the caller wrote and
 * is taken as given, everything after it is composed here. Nothing ahead
 * of the first conversion is transformed, so the offset is the same in
 * the pattern and in its expansion.
 *
 * @retval >=0 offset of that separator within the pattern
 * @retval  -1 there is none, so the whole name is composed relative to
 *             the current directory
 */
static ssize_t pattern_literal_head(const char *pattern)
{
    const char *pct = strchr(pattern, '%');
    size_t limit = (NULL == pct) ? strlen(pattern) : (size_t) (pct - pattern);
    ssize_t head = -1;
    size_t i;

    for (i = 0; i < limit; i++) {
        if ('/' == pattern[i]) {
            head = (ssize_t) i;
        }
    }
    return head;
}

/* The host a process runs on, as the job's data has it, or NULL if it does
 * not say. The caller frees it */
static char *source_hostname(const pmix_proc_t *name)
{
    pmix_info_t optional;
    pmix_status_t rc;
    pmix_kval_t *kv;
    char *host = NULL;
    pmix_cb_t cb;

    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = (pmix_proc_t *) name;
    cb.key = PMIX_HOSTNAME;
    cb.info = &optional;
    cb.ninfo = 1;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs);
        /* the union must not be read until the type says which member is
         * live, and a string member may legitimately be NULL */
        if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type &&
            NULL != kv->value->data.string) {
            host = strdup(kv->value->data.string);
        }
        if (NULL != kv) {
            PMIX_RELEASE(kv);
        }
    }
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&optional);
    return host;
}

/* Who is to read a job's output files - see docs/hosts/access-control.rst.
 * By default only the job's owner reads them. A group the owner allowed in
 * the job's access list may too. */
typedef struct {
    uid_t owner;
    gid_t owner_gid; /* the group the owner's work is done as */
    gid_t group;     /* a group the access list names, else the owner's */
    bool listed;     /* the group is one the access list names */
    mode_t dmode;    /* for the directories the owner creates */
} pmix_iof_perms_t;

static void output_perms(pmix_namespace_t *nptr, pmix_iof_perms_t *op)
{
    bool known = (PMIX_OWNER_UNKNOWN != nptr->access.source);

    op->owner = known ? nptr->access.uid : geteuid();
    op->owner_gid = known ? nptr->access.gid : getegid();
    op->listed = (0 < nptr->access.ngids);
    if (op->listed) {
        op->group = (gid_t) nptr->access.gids[0];
    } else {
        op->group = op->owner_gid;
    }
    /* the owner creates the directories, so they can be the owner's alone
     * - entered by a group the owner allowed, too */
    op->dmode = op->listed ? (S_IRWXU | S_IRGRP | S_IXGRP) : S_IRWXU;
}

/* Where an output file goes. Everything about it is done as the job's
 * owner - see open_output(). Handed to another thread, so it is one block
 * of memory with the strings in it - see output_as_owner() */
typedef struct {
    pmix_iof_perms_t op;
    const char *prefix; /* the caller's own directory, created as one path; NULL for none */
    const char *root;   /* what the rest is opened under */
    const char *subdir; /* levels PMIx composed under root, made one at a time; NULL for none */
    const char *file;   /* the file, relative to root */
    bool append;        /* we wrote it before - add to what is in it */
} pmix_iof_output_t;

/* Is fd a file we may write output to: a regular file with one name,
 * owned by the job's owner? The name is one we composed, but it may sit
 * in a directory the owner controls, so a file reached through a second
 * name is some other file - and one the owner does not own is not theirs
 * to have written over, even where they could write it themselves */
static bool output_file_ok(int fd, uid_t owner)
{
    struct stat buf;

    return (0 == fstat(fd, &buf) && S_ISREG(buf.st_mode) && 1 == buf.st_nlink &&
            owner == buf.st_uid);
}

/* Create the directories and open the file - run AS THE JOB'S OWNER, in
 * a child (pmix_util_run_as_child): one that has dropped to the owner, or
 * one that simply is us when we are the owner - a child either way, so
 * that a path on a filesystem that does not answer holds the owner's
 * thread for no longer than runas_timeout whoever the job is. So the kernel applies the owner's
 * own permissions to every path the owner named: a privileged server
 * neither creates nor writes anything there the owner could not, nor
 * changes the owner or mode of anything.
 *
 * The file is opened without O_TRUNC, checked, and only then emptied and
 * given its group and mode, through its descriptor. Nothing may be logged
 * here: in a child, the logging locks are not safe to take. Returns the
 * descriptor, or -1. */
static int open_output(void *arg)
{
    pmix_iof_output_t *out = (pmix_iof_output_t *) arg;
    const pmix_iof_perms_t *op = &out->op;
    mode_t mode = S_IRUSR | S_IWUSR;
    int rc, fd;

    if (NULL != out->prefix) {
        rc = pmix_os_dirpath_create(out->prefix, op->dmode);
        if (PMIX_SUCCESS != rc && PMIX_ERR_EXISTS != rc) {
            return -1;
        }
    }
    if (NULL != out->subdir) {
        rc = pmix_os_dirpath_create_under(out->root, out->subdir, op->dmode);
        if (PMIX_SUCCESS != rc && PMIX_ERR_EXISTS != rc) {
            return -1;
        }
        /* a group the owner allowed has to be able to reach the file */
        if (op->listed) {
            (void) pmix_os_dirpath_chgrp_under(out->root, out->subdir, op->group);
        }
    }
    fd = pmix_os_dirpath_open_file_under(out->root, out->file, O_CREAT | O_RDWR,
                                         S_IRUSR | S_IWUSR);
    if (0 > fd) {
        return -1;
    }
    if (!output_file_ok(fd, op->owner) ||
        (out->append ? (off_t) -1 == lseek(fd, 0, SEEK_END) : 0 != ftruncate(fd, 0))) {
        close(fd);
        return -1;
    }
    if (out->append) {
        /* what is in it already may be another job's of the same owner: it
         * stays as readable as that job made it */
        return fd;
    }
    if (op->listed && 0 == fchown(fd, (uid_t) -1, op->group)) {
        mode |= S_IRGRP;
    }
    (void) fchmod(fd, mode);
    return fd;
}

/* An output file could not be created or opened as the job's owner -
 * a directory the owner cannot write, say. The output meant for it is
 * not written there. Say so once per job, naming the first such file;
 * every one is still noted at verbose level. The notice is delivered as
 * one about that job, so a notice for another job is not counted as a
 * duplicate of it.
 *
 * The file's sink stays, as a placeholder: the next chunk for the stream
 * finds it rather than nothing, which would have it open the file again.
 * Every attempt is a fork, and write_output() is asked once per chunk. */
static void output_not_opened(pmix_iof_file_t *file, const char *nspace, const char *path,
                              uid_t owner, bool first)
{
    pmix_namespace_t *ns;
    pmix_iof_sink_t *sink;
    char *msg;

    pmix_output_verbose(2, pmix_server_globals.iof_output,
                        "IOF: output file %s of job %s could not be opened as uid %lu, or is "
                        "not a regular file of theirs with one name - not written",
                        path, nspace, (unsigned long) owner);
    if (NULL != file) {
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            PMIX_LIST_FOREACH (sink, &ns->sinks, pmix_iof_sink_t) {
                if (file == sink->wev.file) {
                    sink->unopened = true;
                }
            }
        }
    }
    if (!first) {
        return;
    }
    msg = pmix_show_help_string("help-pmix-server.txt", "iof-file-not-opened", true,
                                nspace, path, (unsigned long) owner);
    if (NULL != msg) {
        pmix_show_help_norender(nspace, "help-pmix-server.txt", "iof-file-not-opened", msg);
        free(msg);
    }
}

/* Have an output file opened as the job's owner, with the groups the host
 * gave for it, on the owner's thread. "path" is the whole name of the
 * file, for what is said of it. Returns the file, or NULL if no attempt
 * could be made - a failure of our own. That the file could not be opened
 * is learned later, by output_not_opened() */
static pmix_iof_file_t *output_as_owner(pmix_namespace_t *nptr, const pmix_iof_perms_t *op,
                                        const char *prefix, const char *root,
                                        const char *subdir, const char *name, const char *path,
                                        bool append)
{
    const char *from[4] = {prefix, root, subdir, name};
    const char *to[4] = {NULL, NULL, NULL, NULL};
    pmix_iof_output_t *out;
    pmix_iof_file_t *file;
    gid_t *gids = NULL;
    size_t ngids = 0, len = sizeof(*out);
    char *at;
    int n;

    if (NULL == nptr->jobfiles) {
        nptr->jobfiles = pmix_iof_jobfiles_new(nptr->nspace);
        if (NULL == nptr->jobfiles) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return NULL;
        }
    }
    for (n = 0; n < 4; n++) {
        len += (NULL == from[n]) ? 0 : strlen(from[n]) + 1;
    }
    out = (pmix_iof_output_t *) malloc(len);
    if (NULL == out) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }
    at = (char *) (out + 1);
    for (n = 0; n < 4; n++) {
        if (NULL != from[n]) {
            len = strlen(from[n]) + 1;
            memcpy(at, from[n], len);
            to[n] = at;
            at += len;
        }
    }
    out->op = *op;
    out->prefix = to[0];
    out->root = to[1];
    out->subdir = to[2];
    out->file = to[3];
    out->append = append;
    if (geteuid() != op->owner || getegid() != op->owner_gid) {
        if (PMIX_SUCCESS != pmix_server_user_groups(op->owner, op->owner_gid, &gids, &ngids)) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            free(out);
            return NULL;
        }
    }
    file = pmix_iof_writer_open(op->owner, op->owner_gid, gids, ngids, open_output, out,
                                &out->append, path, nptr->jobfiles, output_not_opened);
    free(gids);
    if (NULL == file) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        free(out);
    }
    return file;
}

/* Create the directories a composed output name needs, then open it.
 *
 * The caller's own prefix is created as one path, exactly as it was
 * before any of this was composed a component at a time: it is text the
 * caller wrote, and a caller naming a directory tree that does not exist
 * yet expects it to be made.  Only what PMIx composes BELOW that prefix
 * is walked a component at a time - see pattern_literal_head() for where
 * the prefix ends, and pmix_os_dirpath_create_under() for why the rest
 * cannot be handed to the kernel as one string. All of it is done as the
 * job's owner. */
static pmix_iof_file_t *open_composed_output(pmix_namespace_t *nptr, const char *name,
                                             const pmix_iof_perms_t *op, bool append)
{
    ssize_t head = pattern_literal_head(nptr->iof_flags.file);
    pmix_iof_file_t *file;
    char *root, *subdir = NULL;
    const char *sep;
    const char *tail;

    if (0 > head) {
        root = strdup(".");
        tail = name;
    } else if (0 == head) {
        root = strdup("/");
        tail = name + 1;
    } else {
        root = (char *) malloc((size_t) head + 1);
        if (NULL != root) {
            memcpy(root, name, (size_t) head);
            root[head] = '\0';
        }
        tail = name + head + 1;
    }
    if (NULL == root) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }
    /* any directory levels inside the composed part */
    sep = strrchr(tail, '/');
    if (NULL != sep) {
        subdir = strndup(tail, (size_t) (sep - tail));
        if (NULL == subdir) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            free(root);
            return NULL;
        }
    }
    /* The caller's own prefix has to exist before anything can be walked
     * under it, and nothing else will create it */
    file = output_as_owner(nptr, op, (0 < head) ? root : NULL, root, subdir, tail, name,
                           append);
    free(subdir);
    free(root);
    return file;
}

/* The file a job's output goes to under PMIX_IOF_OUTPUT_TO_DIRECTORY -
 * <directory>/<nspace>/rank.N/<file> - opened as the job's owner */
static pmix_iof_file_t *open_directory_output(pmix_namespace_t *nptr, const char *outdir,
                                              const char *outfile, const pmix_iof_perms_t *op)
{
    const char *directory = nptr->iof_flags.directory;
    pmix_iof_file_t *file;
    char *path;

    pmix_asprintf(&path, "%s/%s", directory, outfile);
    /* The caller's own directory is created as one path - it is theirs to
     * name, and naming one that does not exist yet is the ordinary case -
     * and only the namespace and rank levels below it are walked a
     * component at a time. An existing directory is fine: the job may
     * legitimately be writing into one that is already there (a rerun,
     * or another rank that got here first) */
    file = output_as_owner(nptr, op, directory, directory, outdir, outfile,
                           (NULL == path) ? outfile : path, false);
    free(path);
    return file;
}

/* How wide the zero-padded rank field has to be for a job of this size.
 *
 * It is the LAST rank that sets the width, not the count: ranks run
 * 0..nprocs-1. Measuring the count instead made every job whose size is
 * an exact power of ten pad one digit wider than it needs - a 10-rank job
 * wrote rank.00 through rank.09, against the "%R is the rank, zero-padded
 * to the width of the job's largest rank" contract in pmix_iof.h. The
 * sizes in between were right, which is why it went unnoticed. */
int pmix_iof_rank_digits(pmix_rank_t nprocs)
{
    int numdigs = 1;
    unsigned long np;

    if (2 > nprocs) {
        return numdigs;
    }
    np = (unsigned long) (nprocs - 1) / 10;
    while (0 < np) {
        numdigs++;
        np = np / 10;
    }
    return numdigs;
}

/* Open the output sink of one rank's stream: a file under the job's
 * directory, or one named for its file. Returns NULL for a failure of our
 * own. */
static pmix_iof_write_event_t *pmix_iof_setup(pmix_namespace_t *nptr, pmix_rank_t rank,
                                              pmix_iof_channel_t stream)
{
    bool out = (0 != (PMIX_FWD_STDOUT_CHANNEL & stream) || nptr->iof_flags.merge);
    pmix_iof_file_t *file;
    pmix_iof_channel_t tag;
    char *outdir, *outfile = NULL, *host;
    pmix_iof_sink_t *snk;
    bool before = false;
    pmix_iof_perms_t op;
    pmix_proc_t src;
    pmix_status_t rc;
    int numdigs;

    pmix_output_verbose(5, pmix_server_globals.iof_output,
                        "IOF SETUP %s %u",
                        nptr->nspace, rank);
    PMIX_LOAD_PROCID(&src, nptr->nspace, rank);
    output_perms(nptr, &op);
    numdigs = pmix_iof_rank_digits(nptr->nprocs);

    if (NULL != nptr->iof_flags.directory) {
        /* Construct the part of the directory PMIx composes itself, kept
         * separate from the part the caller handed us. iof_flags.directory
         * is theirs and is taken as given; the namespace and rank
         * components below it are ours, and are built one at a time so
         * that a symlink at either does not send the output files
         * somewhere the caller never named - see
         * pmix_os_dirpath_create_under(). */
        pmix_asprintf(&outdir, "%s/rank.%0*u", nptr->nspace, numdigs, rank);
        if (NULL == outdir) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return NULL;
        }
        pmix_asprintf(&outfile, "%s/%s", outdir, out ? "stdout" : "stderr");
        if (NULL == outfile) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            free(outdir);
            return NULL;
        }
        file = open_directory_output(nptr, outdir, outfile, &op);
        free(outdir);
    } else if (NULL != nptr->iof_flags.file) {
        if (nptr->iof_flags.pattern) {
            /* the name is the caller's to compose - expand its
             * conversions and annotate it with nothing but the stream */
            host = source_hostname(&src);
            if (NULL == host) {
                /* a server writes the output of processes on its own
                 * node; anyone else was sent it from somewhere */
                host = strdup((PMIX_PEER_IS_TOOL(pmix_globals.mypeer) ||
                               NULL == pmix_globals.hostname)
                                  ? "unknown" : pmix_globals.hostname);
            }
            rc = pmix_iof_expand_pattern(nptr->iof_flags.file, nptr->nspace, rank, numdigs,
                                         host, out ? ".out" : ".err", &outfile);
            free(host);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
                return NULL;
            }
        } else {
            pmix_asprintf(&outfile, "%s.%s.%0*u.%s", nptr->iof_flags.file,
                          nptr->nspace, numdigs, rank, out ? "out" : "err");
        }
        /* pmix_asprintf leaves the pointer NULL when it fails, and
         * everything below this point takes the name apart */
        if (NULL == outfile) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return NULL;
        }
        /* The directories come from the FINAL name, not from the one
         * we were handed: a pattern may put conversions in the
         * directory part ("%h/rank-%R"), and creating the raw name's
         * dirname would create a directory literally called "%h" and
         * then fail to open the file in the one the pattern actually
         * named. Those expanded levels are composed here rather than
         * given to us, so they are built a component at a time. */
        if (nptr->iof_flags.pattern) {
            /* any number of processes can be given this name */
            if (NULL == nptr->filenames) {
                nptr->filenames = pmix_iof_names_new();
                if (NULL == nptr->filenames) {
                    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    free(outfile);
                    return NULL;
                }
            }
            file = pmix_iof_names_share(nptr->filenames, outfile, &before);
            if (NULL == file) {
                file = open_composed_output(nptr, outfile, &op, before);
                if (NULL != file) {
                    pmix_iof_names_record(nptr->filenames, outfile, file);
                }
            }
        } else {
            file = open_composed_output(nptr, outfile, &op, false);
        }
    } else {
        return NULL;
    }
    free(outfile);
    if (NULL == file) {
        return NULL;
    }

    /* A stderr sink is tagged with stddiag as well because that is where
     * stddiag is written (see pmix_iof_write_output): a sink that claims
     * only stderr is never matched by the stddiag lookup, so every stddiag
     * chunk would build another sink - opening this same file again and
     * discarding what is already in it */
    if (nptr->iof_flags.merge) {
        tag = PMIX_FWD_ALL_CHANNELS;
    } else if (out) {
        tag = PMIX_FWD_STDOUT_CHANNEL;
    } else {
        tag = PMIX_FWD_STDERR_CHANNEL | PMIX_FWD_STDDIAG_CHANNEL;
    }
    snk = PMIX_NEW(pmix_iof_sink_t);
    if (NULL == snk) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        pmix_iof_writer_close(file);
        return NULL;
    }
    PMIX_IOF_SINK_DEFINE(snk, &src, -1, tag, pmix_iof_write_handler);
    snk->wev.file = file;
    pmix_list_append(&nptr->sinks, &snk->super);
    return &snk->wev;
}

void pmix_iof_init_flags(pmix_iof_flags_t *flags)
{
    memset(flags, 0, sizeof(pmix_iof_flags_t));
    flags->nocopy = true;
}

void pmix_iof_check_flags(pmix_info_t *info, pmix_iof_flags_t *flags)
{
    if (PMIX_CHECK_KEY(info, PMIX_IOF_TAG_OUTPUT) ||
        PMIX_CHECK_KEY(info, PMIX_TAG_OUTPUT)) {
        flags->tag = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TAG_DETAILED_OUTPUT)) {
        flags->tag_detailed = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TAG_FULLNAME_OUTPUT)) {
        flags->tag_fullname = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_RANK_OUTPUT)) {
        flags->rank = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_TIMESTAMP_OUTPUT) ||
               PMIX_CHECK_KEY(info, PMIX_TIMESTAMP_OUTPUT)) {
        flags->timestamp = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_XML_OUTPUT)) {
        flags->xml = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_OUTPUT_TO_FILE) ||
               PMIX_CHECK_KEY(info, PMIX_OUTPUT_TO_FILE)) {
        /* the value's type is under the caller's control - a name that
         * is not a string must be ignored rather than strdup'd from
         * whatever else shares the union */
        if (PMIX_STRING == info->value.type && NULL != info->value.data.string) {
            /* this walks an array the caller composed, so the key can
             * appear more than once - the last one wins, but only if the
             * one before it is given back first */
            if (NULL != flags->file) {
                free(flags->file);
            }
            flags->file = strdup(info->value.data.string);
            flags->set = true;
            flags->local_output = true;
            flags->local_output_given = true;
        }
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_OUTPUT_TO_DIRECTORY) ||
               PMIX_CHECK_KEY(info, PMIX_OUTPUT_TO_DIRECTORY)) {
        if (PMIX_STRING == info->value.type && NULL != info->value.data.string) {
            /* see the note on the file case above */
            if (NULL != flags->directory) {
                free(flags->directory);
            }
            flags->directory = strdup(info->value.data.string);
            flags->set = true;
            flags->local_output = true;
            flags->local_output_given = true;
        }
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_FILE_ONLY) ||
               PMIX_CHECK_KEY(info, PMIX_OUTPUT_NOCOPY)) {
        flags->nocopy = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_FILE_WRITER)) {
        /* a qualifier, like the pattern below: it says who writes the
         * files, not how output looks */
        if (PMIX_PROC == info->value.type && NULL != info->value.data.proc) {
            PMIX_XFER_PROCID(&flags->writer, info->value.data.proc);
            flags->writer_given = true;
        }
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_MERGE_STDERR_STDOUT) ||
               PMIX_CHECK_KEY(info, PMIX_MERGE_STDERR_STDOUT)) {
        flags->merge = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_LOCAL_OUTPUT)) {
        flags->local_output = PMIX_INFO_TRUE(info);
        flags->set = true;
        flags->local_output_given = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_OUTPUT_RAW)) {
        flags->raw = PMIX_INFO_TRUE(info);
        flags->set = true;
    } else if (PMIX_CHECK_KEY(info, PMIX_IOF_FILE_PATTERN)) {
        flags->pattern = PMIX_INFO_TRUE(info);
        /* don't mark as set here as this is just a qualifier */
    } else if (PMIX_CHECK_KEY(info, PMIX_FWD_STDOUT) ||
               PMIX_CHECK_KEY(info, PMIX_FWD_STDERR) ||
               PMIX_CHECK_KEY(info, PMIX_FWD_STDDIAG)) {
        /* which channels a job's spawn named - not formatting, so not
         * "set". A spawn request's own are read by
         * pmix_server_spawn_parser(), and do not come here */
        pmix_iof_channel_t ch;

        if (PMIX_CHECK_KEY(info, PMIX_FWD_STDOUT)) {
            ch = PMIX_FWD_STDOUT_CHANNEL;
        } else if (PMIX_CHECK_KEY(info, PMIX_FWD_STDERR)) {
            ch = PMIX_FWD_STDERR_CHANNEL;
        } else {
            ch = PMIX_FWD_STDDIAG_CHANNEL;
        }
        if (PMIX_INFO_TRUE(info)) {
            flags->fwd |= ch;
        } else {
            flags->fwd &= ~ch;
        }
        flags->fwd_given = true;
    }
}

static pmix_namespace_t *add_writer_directives(const pmix_proc_t *source, pmix_iof_req_t *req,
                                               const pmix_info_t *info, size_t ninfo,
                                               pmix_info_t **xinfo, size_t *nxinfo);
static bool add_source_host(const pmix_proc_t *source, pmix_iof_req_t *req,
                            const pmix_info_t *info, size_t ninfo,
                            pmix_info_t **zinfo, size_t *nzinfo);
static void source_host_sent(pmix_iof_req_t *req, pmix_rank_t rank);
static void take_format(pmix_iof_flags_t *to, const pmix_iof_flags_t *from);
static bool add_job_directives(const pmix_proc_t *source, pmix_iof_req_t *req,
                               const pmix_info_t *info, size_t ninfo,
                               pmix_info_t **yinfo, size_t *nyinfo);
static bool is_jobdir_key(const char *key);

pmix_status_t pmix_iof_process_iof(pmix_iof_channel_t channels, const pmix_proc_t *source,
                                   const pmix_byte_object_t *bo, const pmix_info_t *info,
                                   size_t ninfo, pmix_iof_req_t *req)
{
    bool match;
    size_t m;
    pmix_buffer_t *msg;
    pmix_status_t rc;
    pmix_namespace_t *told;
    pmix_info_t *xinfo = NULL, *yinfo = NULL, *zinfo = NULL;
    size_t nxinfo = 0, nyinfo = 0, nzinfo = 0;
    bool jobdirs, srchost;

    /* if the channel wasn't included, then ignore it */
    if (!(channels & req->channels)) {
        return PMIX_SUCCESS;
    }
    /* see if the source matches the request */
    match = false;
    for (m = 0; m < req->nprocs; m++) {
        if (PMIX_CHECK_PROCID(source, &req->procs[m])) {
            match = true;
            break;
        }
    }
    if (!match) {
        return PMIX_SUCCESS;
    }
    /* a request registered locally by a client - or by a launcher that
     * has an upstream server of its own - has no requestor peer to send
     * to; its IO reaches it through its own callback instead. The
     * server's request array holds both kinds */
    if (NULL == req->requestor) {
        return PMIX_SUCCESS;
    }
    /* never forward back to the source! This can happen if the source
     * is a launcher - also, never forward to a peer that is no
     * longer with us */
    if (NULL == req->requestor->info || req->requestor->finalized) {
        return PMIX_SUCCESS;
    }
    if (PMIX_CHECK_NAMES(source, &req->requestor->info->pname)) {
        return PMIX_SUCCESS;
    }
    /* never forward to myself */
    if (PMIX_CHECK_NAMES(&req->requestor->info->pname, &pmix_globals.myid)) {
        return PMIX_SUCCESS;
    }

    /* setup the msg */
    if (NULL == (msg = PMIX_NEW(pmix_buffer_t))) {
        PMIX_ERROR_LOG(PMIX_ERR_OUT_OF_RESOURCE);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    /* provide the source */
    PMIX_BFROPS_PACK(rc, req->requestor, msg, source, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* provide the channel */
    PMIX_BFROPS_PACK(rc, req->requestor, msg, &channels, 1, PMIX_IOF_CHANNEL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* provide their local handler ID so they know which cbfunc to use */
    PMIX_BFROPS_PACK(rc, req->requestor, msg, &req->remote_id, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    /* the first of a job's output to go to its file writer brings the
     * file directives with it - see PMIX_IOF_FILE_WRITER */
    told = add_writer_directives(source, req, info, ninfo, &xinfo, &nxinfo);
    if (NULL != told) {
        info = xinfo;
        ninfo = nxinfo;
    }
    /* ...and the first of a job's output to go to each recipient brings
     * the job's formatting directives - see PMIX_IOF_JOB_DIRECTIVES */
    jobdirs = add_job_directives(source, req, info, ninfo, &yinfo, &nyinfo);
    if (NULL != yinfo) {
        info = yinfo;
        ninfo = nyinfo;
    }
    /* ...and the first of each process's, where it runs */
    srchost = add_source_host(source, req, info, ninfo, &zinfo, &nzinfo);
    if (NULL != zinfo) {
        info = zinfo;
        ninfo = nzinfo;
    }
    /* pack the number of info's provided */
    PMIX_BFROPS_PACK(rc, req->requestor, msg, &ninfo, 1, PMIX_SIZE);
    /* if some were provided, then pack them too */
    if (PMIX_SUCCESS == rc && 0 < ninfo) {
        PMIX_BFROPS_PACK(rc, req->requestor, msg, info, ninfo, PMIX_INFO);
    }
    if (NULL != xinfo) {
        PMIx_Info_free(xinfo, nxinfo);
    }
    if (NULL != yinfo) {
        PMIx_Info_free(yinfo, nyinfo);
    }
    if (NULL != zinfo) {
        PMIx_Info_free(zinfo, nzinfo);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* pack the data */
    PMIX_BFROPS_PACK(rc, req->requestor, msg, bo, 1, PMIX_BYTE_OBJECT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }

    /* Send it to the requestor. PMIX_OPERATION_SUCCEEDED is how this
     * function says "a registrant took these bytes", and the server's
     * push handler reads it as permission to neither cache the chunk nor
     * keep the cached copy it already has (see process_cache() and the
     * walk in pmix_server_iof.c). A send that failed delivered nothing,
     * so saying it succeeded discards the output and reports success to
     * the host - report the failure instead, and let the caller cache
     * the chunk for a registrant that can still be reached.
     *
     * That covers only what fails here, before the send is handed to the
     * progress thread. A send refused there, because the peer's send
     * queue is full (pmix_ptl_base_queue_full), is refused after this
     * returns: the chunk is dropped with the connection, and is not
     * cached. */
    PMIX_PTL_SEND_ONEWAY(rc, req->requestor, msg, PMIX_PTL_TAG_IOF);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return rc;
    }
    if (NULL != told) {
        told->writer_told = true;
    }
    if (jobdirs) {
        /* recorded whether or not the job had any directives to send:
         * the answer does not change, and asking again costs a lookup
         * per chunk */
        PMIx_Argv_append_nosize(&req->jobdirs_sent, source->nspace);
    }
    if (srchost) {
        source_host_sent(req, source->rank);
    }
    return PMIX_OPERATION_SUCCEEDED;
}

pmix_byte_object_t* pmix_iof_prep_output(const pmix_proc_t *name,
                                         pmix_iof_flags_t *myflags,
                                         pmix_iof_channel_t stream,
                                         const pmix_byte_object_t *bo)
{
    char starttag[PMIX_IOF_BASE_TAG_MAX], endtag[PMIX_IOF_BASE_TAG_MAX], *suffix;
    char timestamp[PMIX_IOF_BASE_TAG_MAX], outtag[PMIX_IOF_BASE_TAG_MAX];
    char begintag[PMIX_IOF_BASE_TAG_MAX];
    char **segments = NULL;
    pmix_byte_object_t *output;
    size_t offset, j, n, m, bufsize;
    char *buffer, qprint[15], *cptr;
    unsigned char uc;
    const char *usestring, *at;
    bool bufcopy;
    pmix_cb_t cb2;
    pmix_info_t optional;
    pmix_kval_t *kv;
    pid_t pid;
    char *pidstring;
    pmix_status_t rc;

    /* setup output object */
    output = PMIx_Byte_object_create(1);
    if (NULL == output) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }

    /* if 0 bytes, then just pass it so the fd can be closed
     * after it writes everything out
     */
    if (0 == bo->size) {
        // the byte object was initialized to empty
        return output;
    }

    memset(begintag, 0, PMIX_IOF_BASE_TAG_MAX);
    memset(starttag, 0, PMIX_IOF_BASE_TAG_MAX);
    memset(endtag, 0, PMIX_IOF_BASE_TAG_MAX);
    memset(timestamp, 0, PMIX_IOF_BASE_TAG_MAX);
    memset(outtag, 0, PMIX_IOF_BASE_TAG_MAX);
    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);

    if (PMIX_FWD_STDOUT_CHANNEL & stream) {
        /* write the bytes to stdout */
        suffix = "stdout";
    } else if (PMIX_FWD_STDERR_CHANNEL & stream) {
        /* write the bytes to stderr */
        suffix = "stderr";
    } else if (PMIX_FWD_STDDIAG_CHANNEL & stream) {
        /* write the bytes to stderr */
        suffix = "stddiag";
    } else {
        /* error - this should never happen */
        PMIX_ERROR_LOG(PMIX_ERR_VALUE_OUT_OF_BOUNDS);
        pmix_output_verbose(1, pmix_client_globals.iof_output, "%s stream %0x",
                             PMIX_NAME_PRINT(&pmix_globals.myid), stream);
        PMIx_Byte_object_free(output, 1);
        return NULL;
    }


    if (!myflags->set) {
        /* the data is not to be tagged - just copy it
         * and move on to processing
         */
        output->bytes = (char*)malloc(bo->size);
        if (NULL == output->bytes) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            PMIx_Byte_object_free(output, 1);
            return NULL;
        }
        memcpy(output->bytes, bo->bytes, bo->size);
        output->size = bo->size;
        return output;
    }

    /* if this is to be xml tagged, create a tag with the correct syntax - we do not allow
     * timestamping of xml output
     */
    if (myflags->xml) {
        if (myflags->tag) {
            /* find the '@' delimiter in the nspace */
            at = strrchr(name->nspace, '@');
            if (NULL == at) {
                usestring = name->nspace;  // just use the whole thing
            } else {
                ++at;
                usestring = at; // use the jobid portion
            }
            pmix_snprintf(begintag, PMIX_IOF_BASE_TAG_MAX,
                          "<%s %s=\"%s\" rank=\"%s\"", suffix,
                          (usestring == name->nspace) ? "nspace" : "jobid",
                          usestring, PMIX_RANK_PRINT(name->rank));
        } else if (myflags->tag_fullname) {
            pmix_snprintf(begintag, PMIX_IOF_BASE_TAG_MAX,
                          "<%s nspace=\"%s\" rank=\"%s\"", suffix,
                          name->nspace, PMIX_RANK_PRINT(name->rank));
        } else if (myflags->tag_detailed) {
            /* we need the hostname and pid of the source */
            PMIX_CONSTRUCT(&cb2, pmix_cb_t);
            cb2.proc = (pmix_proc_t*)name;
            cb2.key = PMIX_HOSTNAME;
            cb2.info = &optional;
            cb2.ninfo = 1;
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb2);
            if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
                kv = (pmix_kval_t*)pmix_list_remove_first(&cb2.kvs);
                /* the union must not be read until the type says which
                 * member is live, and a string member may legitimately be
                 * NULL - "unknown" is what this reports for a hostname it
                 * cannot get, so use it here too rather than strdup(NULL) */
                if (NULL != kv && NULL != kv->value &&
                    PMIX_STRING == kv->value->type &&
                    NULL != kv->value->data.string) {
                    cptr = strdup(kv->value->data.string);
                } else {
                    cptr = strdup("unknown");
                }
                if (NULL != kv) {
                    PMIX_RELEASE(kv);
                }
            } else {
                cptr = strdup("unknown");
            }
            PMIX_DESTRUCT(&cb2);
            /* get the pid */
            PMIX_CONSTRUCT(&cb2, pmix_cb_t);
            cb2.proc = (pmix_proc_t*)name;
            cb2.key = PMIX_PROC_PID;
            cb2.info = &optional;
            cb2.ninfo = 1;
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb2);
            if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
                kv = (pmix_kval_t*)pmix_list_remove_first(&cb2.kvs);
                /* PMIx_Value_get_number reads value->type without screening
                 * the pointer, so the kval has to carry a value at all */
                if (NULL != kv && NULL != kv->value &&
                    PMIX_SUCCESS == PMIx_Value_get_number(kv->value, &pid, PMIX_PID)) {
                    pmix_asprintf(&pidstring, "%u", (unsigned int) pid);
                } else {
                    pidstring = strdup("unknown");
                }
                if (NULL != kv) {
                    PMIX_RELEASE(kv);
                }
            } else {
                pidstring = strdup("unknown");
            }
            PMIX_DESTRUCT(&cb2);

            /* both of these are strdup'd above, including the "unknown"
             * fallbacks, so an allocation failure leaves a NULL that a
             * "%s" may not be handed */
            pmix_snprintf(begintag, PMIX_IOF_BASE_TAG_MAX,
                          "<%s nspace=\"%s\" rank=\"%s\"[\"%s\":\"%s\"",
                          suffix, name->nspace,
                          PMIX_RANK_PRINT(name->rank),
                          (NULL == cptr) ? "unknown" : cptr,
                          (NULL == pidstring) ? "unknown" : pidstring);
            free(cptr);
            free(pidstring);
        } else if (myflags->rank) {
            pmix_snprintf(begintag, PMIX_IOF_BASE_TAG_MAX,
                     "<%s rank=\"%s\"", suffix,
                     PMIX_RANK_PRINT(name->rank));
        } else if (myflags->timestamp) {
            pmix_snprintf(begintag, PMIX_IOF_BASE_TAG_MAX,
                     "<%s rank=\"%s\"", suffix,
                     PMIX_RANK_PRINT(name->rank));
        } else {
            pmix_snprintf(begintag, PMIX_IOF_BASE_TAG_MAX,
                     "<%s rank=\"%s\"", suffix,
                     PMIX_RANK_PRINT(name->rank));
        }
        pmix_snprintf(endtag, PMIX_IOF_BASE_TAG_MAX,
                 "</%s>", suffix);
    } else {
        if (myflags->tag) {
            /* find the '@' delimiter in the nspace */
            at = strrchr(name->nspace, '@');
            if (NULL == at) {
                usestring = name->nspace;  // just use the whole thing
            } else {
                ++at;
                usestring = at; // use the jobid portion
            }
            pmix_snprintf(outtag, PMIX_IOF_BASE_TAG_MAX,
                          "[%s,%s]<%s>: ",
                          usestring,
                          PMIX_RANK_PRINT(name->rank),
                          suffix);
        } else if (myflags->tag_detailed) {
            if (myflags->tag_fullname) {
                usestring = name->nspace;
            } else {
                /* find the '@' delimiter in the nspace */
                at = strrchr(name->nspace, '@');
                if (NULL == at) {
                    usestring = name->nspace;  // just use the whole thing
                } else {
                    ++at;
                    usestring = at; // use the jobid portion
                }
            }
            /* we need the hostname and pid of the source */
            PMIX_CONSTRUCT(&cb2, pmix_cb_t);
            cb2.proc = (pmix_proc_t*)name;
            cb2.key = PMIX_HOSTNAME;
            cb2.info = &optional;
            cb2.ninfo = 1;
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb2);
            if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
                kv = (pmix_kval_t*)pmix_list_remove_first(&cb2.kvs);
                /* the union must not be read until the type says which
                 * member is live, and a string member may legitimately be
                 * NULL - "unknown" is what this reports for a hostname it
                 * cannot get, so use it here too rather than strdup(NULL) */
                if (NULL != kv && NULL != kv->value &&
                    PMIX_STRING == kv->value->type &&
                    NULL != kv->value->data.string) {
                    cptr = strdup(kv->value->data.string);
                } else {
                    cptr = strdup("unknown");
                }
                if (NULL != kv) {
                    PMIX_RELEASE(kv);
                }
            } else {
                cptr = strdup("unknown");
            }
            PMIX_DESTRUCT(&cb2);
            /* get the pid */
            PMIX_CONSTRUCT(&cb2, pmix_cb_t);
            cb2.proc = (pmix_proc_t*)name;
            cb2.key = PMIX_PROC_PID;
            cb2.info = &optional;
            cb2.ninfo = 1;
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb2);
            if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
                kv = (pmix_kval_t*)pmix_list_remove_first(&cb2.kvs);
                /* see the note on the xml form of this above */
                if (NULL != kv && NULL != kv->value &&
                    PMIX_SUCCESS == PMIx_Value_get_number(kv->value, &pid, PMIX_PID)) {
                    pmix_asprintf(&pidstring, "%u", (unsigned int) pid);
                } else {
                    pidstring = strdup("unknown");
                }
                if (NULL != kv) {
                    PMIX_RELEASE(kv);
                }
            } else {
                pidstring = strdup("unknown");
            }
            PMIX_DESTRUCT(&cb2);
            /* see the note on the xml form of this above */
            pmix_snprintf(outtag, PMIX_IOF_BASE_TAG_MAX,
                          "[%s,%s][%s:%s]<%s>: ",
                          usestring,
                          PMIX_RANK_PRINT(name->rank),
                          (NULL == cptr) ? "unknown" : cptr,
                          (NULL == pidstring) ? "unknown" : pidstring,
                          suffix);
            free(cptr);
            free(pidstring);
        } else if (myflags->tag_fullname) {
            pmix_snprintf(outtag, PMIX_IOF_BASE_TAG_MAX,
                          "[%s,%s]<%s>: ",
                          name->nspace,
                          PMIX_RANK_PRINT(name->rank),
                          suffix);
        } else if (myflags->rank) {
            pmix_snprintf(outtag, PMIX_IOF_BASE_TAG_MAX,
                     "[%s]<%s>: ",
                     PMIX_RANK_PRINT(name->rank), suffix);
        }
    }

    /* if we are to timestamp output, start the tag with that */
    if (myflags->timestamp) {
        time_t mytime;
        char tod[32];
        size_t tslen;
        /* ctime() renders into a process-wide static buffer, and the
         * newline strip below then writes into it - so this would corrupt
         * the result of any ctime/asctime the application is holding on
         * another thread. ctime_r gives us our own buffer (26 bytes is
         * the defined maximum) and is allowed to decline a time it cannot
         * represent rather than hand back a NULL to index into */
        time(&mytime);
        if (NULL == ctime_r(&mytime, tod)) {
            pmix_snprintf(tod, sizeof(tod), "unknown");
        } else {
            tslen = strlen(tod);
            if (0 < tslen && '\n' == tod[tslen - 1]) {
                tod[tslen - 1] = '\0'; /* remove trailing newline */
            }
        }
        cptr = tod;

        if (myflags->xml && !myflags->tag && !myflags->rank) {
            pmix_snprintf(timestamp, PMIX_IOF_BASE_TAG_MAX,
                     " timestamp=\"%s\"", cptr);
        } else if (myflags->xml && (myflags->tag || myflags->rank)) {
            pmix_snprintf(timestamp, PMIX_IOF_BASE_TAG_MAX,
                     " timestamp=\"%s\"", cptr);
        } else if (myflags->tag || myflags->rank) {
            pmix_snprintf(timestamp, PMIX_IOF_BASE_TAG_MAX, "[%s]", cptr);
        } else {
            pmix_snprintf(timestamp, PMIX_IOF_BASE_TAG_MAX, "[%s]<%s>: ", cptr, suffix);
        }
    }

    /* start with the starttag */
    if (0 < strlen(begintag)) {
        PMIx_Argv_append_nosize(&segments, begintag);
    }
    /* add the timestamp */
    if (0 < strlen(timestamp)) {
        PMIx_Argv_append_nosize(&segments, timestamp);
    }
    /* add the output tag */
    if (0 < strlen(outtag)) {
        PMIx_Argv_append_nosize(&segments, outtag);
    }
    /* if xml, end the starttag with a '>' */
    if (myflags->xml) {
        PMIx_Argv_append_nosize(&segments, ">");
    }

    /* if we are doing XML, then we need to replace key characters */
    if (myflags->xml) {
        bufsize = bo->size;
        for (n = 0; n < bo->size; n++) {
            /* the payload is arbitrary bytes, so it must be read as
             * unsigned: isprint() is undefined for a negative argument
             * other than EOF, and a signed byte would be escaped as a
             * negative character reference that is not valid XML */
            uc = (unsigned char) bo->bytes[n];
            if ('&' == uc) {
                bufsize += 5;
            } else if ('<' == uc || '>' == uc) {
                bufsize += 4;
            } else if (!isprint(uc)) {
                pmix_snprintf(qprint, sizeof(qprint), "&#%03u;", (unsigned int) uc);
                bufsize += strlen(qprint);
            }
        }
        if (bo->size < bufsize) {
            /* we need to increase the size of our buffer to handle the
             * extra characters we need to add to represent these special
             * cases */
            buffer = malloc(bufsize);
            if (NULL == buffer) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIx_Argv_free(segments);
                PMIx_Byte_object_free(output, 1);
                return NULL;
            }
            memset(buffer, 0, bufsize);
            bufcopy = true;
            m = 0;
            for (n = 0; n < bo->size; n++) {
                /* read unsigned, exactly as the sizing pass above did */
                uc = (unsigned char) bo->bytes[n];
                if ('&' == uc) {
                    buffer[m++] = '&';
                    buffer[m++] = 'a';
                    buffer[m++] = 'm';
                    buffer[m++] = 'p';
                    buffer[m++] = ';';
                } else if ('<' == uc) {
                    buffer[m++] = '&';
                    buffer[m++] = 'l';
                    buffer[m++] = 't';
                    buffer[m++] = ';';
                } else if ('>' == uc) {
                    buffer[m++] = '&';
                    buffer[m++] = 'g';
                    buffer[m++] = 't';
                    buffer[m++] = ';';
                } else if (!isprint(uc)) {
                    pmix_snprintf(qprint, sizeof(qprint), "&#%03u;", (unsigned int) uc);
                    for (j = 0; j < strlen(qprint); j++) {
                        buffer[m++] = qprint[j];
                    }
                } else {
                    buffer[m++] = (char) uc;
                }
            }
            /* the initial bufsize was a worst-case over-estimate used to
             * size the allocation; the actual number of bytes written is
             * "m". Use that downstream so we don't copy the trailing
             * zero-fill into the output. */
            bufsize = m;
        } else {
            buffer = bo->bytes;
            bufsize = bo->size;
            bufcopy = false;
        }
    } else {
        buffer = bo->bytes;
        bufsize = bo->size;
        bufcopy = false;
    }

    /* assemble the output line */
    if (NULL != segments) {
        for (n=0; NULL != segments[n]; n++) {
            output->size += strlen(segments[n]);
        }
    }
    output->size += bufsize;
    output->size += strlen(endtag);
    if (myflags->xml) {
        // add a spot for a trailing newline
        output->size++;
    }

    output->bytes = (char*)malloc(output->size);
    if (NULL == output->bytes) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        if (bufcopy) {
            free(buffer);
        }
        PMIx_Argv_free(segments);
        PMIx_Byte_object_free(output, 1);
        return NULL;
    }
    offset = 0;
    if (NULL != segments) {
        for (n=0; NULL != segments[n]; n++) {
            memcpy(&output->bytes[offset], segments[n], strlen(segments[n]));
            offset += strlen(segments[n]);
        }
    }
    memcpy(&output->bytes[offset], buffer, bufsize);
    offset += bufsize;
    if (0 < strlen(endtag)) {
        memcpy(&output->bytes[offset], endtag, strlen(endtag));
    }
    if (myflags->xml) {
        output->bytes[output->size-1] = '\n';
    }
    if (bufcopy) {
        free(buffer);
    }
    if (NULL != segments) {
        PMIx_Argv_free(segments);
    }
    return output;
}

static pmix_status_t write_output_line(const pmix_proc_t *name,
                                       pmix_iof_write_event_t *channel,
                                       pmix_iof_flags_t *myflags,
                                       pmix_iof_channel_t stream,
                                       bool copystdout, bool copystderr,
                                       const pmix_byte_object_t *bo)
{
    pmix_byte_object_t *wbo;
    pmix_iof_write_output_t *copy;
    pmix_iof_write_output_t *output;
    bool keep = true;

    /* write output data to the corresponding tag */
    if (PMIX_FWD_STDIN_CHANNEL & stream) {
        output = PMIX_NEW(pmix_iof_write_output_t);
        if (NULL == output) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return PMIX_ERR_NOMEM;
        }
        /* copy over the data to be written */
        if (0 < bo->size) {
            /* don't copy 0 bytes - we just need to pass
             * the zero bytes so the fd can be closed
             * after it writes everything out
             */
            output->data = (char*)malloc(bo->size);
            if (NULL == output->data) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_RELEASE(output);
                return PMIX_ERR_NOMEM;
            }
            memcpy(output->data, bo->bytes, bo->size);
        }
        output->numbytes = bo->size;
        goto process;
    }

    // process the stream for output formatting
    wbo = pmix_iof_prep_output(name, myflags, stream, bo);
    if (NULL == wbo) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    output = PMIX_NEW(pmix_iof_write_output_t);
    if (NULL == output) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIx_Byte_object_free(wbo, 1);
        return PMIX_ERR_NOMEM;
    }
    output->data = wbo->bytes;
    output->numbytes = wbo->size;
    // protect returned data region
    wbo->bytes = NULL;
    wbo->size = 0;
    PMIx_Byte_object_free(wbo, 1);

process:
    /* Nothing writes to a channel whose descriptor has been closed, or
     * was never opened, so output for one is not queued; any copies to
     * our own stdout and stderr below are still made */
    if (0 > channel->fd && NULL == channel->file) {
        keep = false;
    } else if (0 == output->numbytes && (2 < channel->fd || NULL != channel->file)) {
        /* The end of one channel. A descriptor or file that carries stdout
         * and stderr together is closed when both have ended, so the
         * marker is passed on only then */
        channel->ended |= stream & (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL);
        if (0 != (channel->carries & ~channel->ended &
                  (PMIX_FWD_STDOUT_CHANNEL | PMIX_FWD_STDERR_CHANNEL))) {
            keep = false;
        }
    }
    /* The copies are a convenience - the caller asked to see the output on
     * its own terminal as well as in the file. A copy we cannot make is
     * dropped rather than allowed to fail the write that matters, below. */
    if (copystdout) {
        copy = PMIX_NEW(pmix_iof_write_output_t);
        if (NULL != copy) {
            copy->data = (char *) malloc(output->numbytes);
            if (NULL == copy->data) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_RELEASE(copy);
            } else {
                memcpy(copy->data, output->data, output->numbytes);
                copy->numbytes = output->numbytes;
                pmix_list_append(&pmix_client_globals.iof_stdout.wev.outputs, &copy->super);
                if (!pmix_client_globals.iof_stdout.wev.pending) {
                    PMIX_IOF_SINK_ACTIVATE(&pmix_client_globals.iof_stdout.wev);
                }
            }
        }
    }
    if (copystderr) {
        copy = PMIX_NEW(pmix_iof_write_output_t);
        if (NULL != copy) {
            copy->data = (char *) malloc(output->numbytes);
            if (NULL == copy->data) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_RELEASE(copy);
            } else {
                memcpy(copy->data, output->data, output->numbytes);
                copy->numbytes = output->numbytes;
                pmix_list_append(&pmix_client_globals.iof_stderr.wev.outputs, &copy->super);
                if (!pmix_client_globals.iof_stderr.wev.pending) {
                    PMIX_IOF_SINK_ACTIVATE(&pmix_client_globals.iof_stderr.wev);
                }
            }
        }
    }

    if (!keep) {
        /* only the copies were wanted of it */
        PMIX_RELEASE(output);
        return PMIX_SUCCESS;
    }

    if (NULL != channel->file) {
        /* its owner's thread writes it */
        if (0 == output->numbytes) {
            pmix_iof_writer_close(channel->file);
            channel->file = NULL;
        } else {
            if (!pmix_iof_writer_put(channel->file, output->data, output->numbytes) &&
                !channel->dropped) {
                channel->dropped = true;
                pmix_show_help("help-pmix-server.txt", "iof-file-backlog", true,
                               name->nspace, (unsigned long) name->rank,
                               (unsigned long) pmix_iof_writer_limit(channel->file));
            }
            output->data = NULL;
        }
        PMIX_RELEASE(output);
        return PMIX_SUCCESS;
    }

    /* add this data to the write list for this fd */
    pmix_list_append(&channel->outputs, &output->super);

    /* is the write event issued? */
    if (!channel->pending) {
        /* issue it */
        pmix_output_verbose(1, pmix_client_globals.iof_output,
                             "%s write:output adding write event",
                             PMIX_NAME_PRINT(&pmix_globals.myid));
        PMIX_IOF_SINK_ACTIVATE(channel);
    }

    return PMIX_SUCCESS;
}

/* Write out whatever we were holding for this source and stream because
 * it had no newline yet.
 *
 * The end of a stream is the last chance to do that - nothing more is
 * coming, so an unterminated final line has to go out now or not at all.
 * It used to go out "not at all": the zero-byte marker took an early exit
 * that never looked at the residual list, so the bytes sat there until
 * something else swept it. A server sweeps it in PMIx_server_finalize,
 * which at least prints the line, but out of order and at shutdown; a
 * client or tool never sweeps it, so a rank whose last write did not end
 * in a newline simply lost that write. */
static void flush_residual(const pmix_proc_t *name, pmix_iof_channel_t stream)
{
    pmix_iof_residual_t *res, *next;
    pmix_status_t rc;

    PMIX_LIST_FOREACH_SAFE(res, next, &pmix_server_globals.iof_residuals, pmix_iof_residual_t) {
        if (!PMIX_CHECK_PROCID(name, &res->name) || !(stream & res->stream)) {
            continue;
        }
        rc = write_output_line(&res->name, res->channel, &res->flags,
                               res->stream, res->copystdout, res->copystderr,
                               &res->bo);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        pmix_list_remove_item(&pmix_server_globals.iof_residuals, &res->super);
        PMIX_RELEASE(res);
    }
}

/* What to format output with when the namespace it came from has nothing to
 * say about it and we are not holding the bytes for a reply. A tool that has
 * a spawn in flight has already parsed that spawn's directives (see
 * stash_spawn_iof_flags() in pmix_client_spawn.c), so those flags are a
 * better guess than the process-wide default - but they are a guess, which
 * is why they are now reached only once the pending cache has declined to
 * hold the output. */
static pmix_iof_flags_t spawn_or_global_flags(void)
{
    if (pmix_globals.spawn_iof_flags.set) {
        return pmix_globals.spawn_iof_flags;
    }
    return pmix_globals.iof_flags;
}

/* The stand-in above answers two questions, and both of its answers have to
 * be used or the second one is silently the process-wide default instead.
 * HOW to format the output is one; WHETHER to write it at all is the other,
 * and that is the one that was being dropped.
 *
 * A tool that spawned a job with an output-to-file directive is told not to
 * write that job's output locally - PMIX_IOF_FILE_ONLY, which is the default
 * for such a spawn, becomes local_output=false on the namespace when the
 * spawn reply lands. Output that arrives BEFORE that reply finds no namespace
 * record, so it fell through to pmix_globals.iof_flags.local_output - true
 * for a tool - and went to the terminal after all. The result was that a
 * nondeterministic subset of the job's output appeared on a terminal the user
 * had asked to keep clean: whichever ranks' first chunk beat the reply.
 *
 * Note what that fix could not do, and why this is no longer the first
 * answer tried: it suppresses the local write but has nowhere to put the
 * output instead, because no file can be opened for a namespace we have not
 * been told about - so a file-only spawn's early output was written nowhere
 * at all. Holding it for the reply is what makes the file reachable. This
 * remains the answer for output past pmix_globals.iof_pending_limit, where
 * suppressing is still better than writing to the wrong place.
 */
static pmix_iof_flags_t stand_in_flags(bool *outputio)
{
    pmix_iof_flags_t flags = spawn_or_global_flags();

    if (flags.local_output_given) {
        *outputio = flags.local_output;
    }
    return flags;
}

/* Take custody of output we cannot yet format, reporting whether we did.
 *
 * The condition is narrow on purpose. Only a tool receives forwarded output
 * for a job it spawned, and only while one of our spawns is unanswered is
 * there a reply coming that can name a namespace - with nothing in flight,
 * output for an unknown namespace is from something else entirely (a
 * PMIx_IOF_pull against a job we did not spawn, say) and holding it would
 * delay it for a reply that never comes.
 *
 * Declining is always safe: the caller then does what it did before this
 * cache existed. That is what the limit relies on, and what makes an
 * allocation failure here a formatting question rather than a lost chunk.
 *
 * Runs on the progress thread, as every caller of pmix_iof_write_output()
 * does, so the list and the byte count need no lock. */
static bool hold_for_spawn_reply(const pmix_proc_t *name,
                                 pmix_iof_channel_t stream,
                                 const pmix_byte_object_t *bo)
{
    pmix_iof_pending_t *pend;

    if (!PMIX_PEER_IS_TOOL(pmix_globals.mypeer) ||
        0 == atomic_load(&pmix_globals.spawns_in_flight)) {
        return false;
    }
    /* output for files whose names only we know has nowhere else to go. It
     * is what the server held for the job before it could answer us, which
     * the server limits */
    if (0 == atomic_load(&pmix_globals.file_spawns_in_flight) &&
        pmix_globals.iof_pending_limit < pmix_globals.iof_pending_bytes + bo->size) {
        return false;
    }
    pend = PMIX_NEW(pmix_iof_pending_t);
    if (PMIX_UNLIKELY(NULL == pend)) {
        return false;
    }
    PMIX_XFER_PROCID(&pend->name, name);
    pend->stream = stream;
    /* a zero-size chunk is the end-of-stream marker and carries no bytes -
     * it still has to be held, or it would overtake the output it ends */
    if (0 < bo->size) {
        pend->bo.bytes = (char *) malloc(bo->size);
        if (PMIX_UNLIKELY(NULL == pend->bo.bytes)) {
            PMIX_RELEASE(pend);
            return false;
        }
        memcpy(pend->bo.bytes, bo->bytes, bo->size);
        pend->bo.size = bo->size;
    }
    pmix_list_append(&pmix_globals.iof_pending, &pend->super);
    pmix_globals.iof_pending_bytes += bo->size;

    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "%s iof: holding %lu bytes from %s pending spawn reply",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        (unsigned long) bo->size, PMIX_NAME_PRINT(name));
    return true;
}

/* Write out everything we were holding, optionally only for one namespace.
 *
 * Each entry is unlinked before it is written, and the write is told not to
 * hold: without that, a spawn whose directives set no flags would find the
 * namespace record still saying nothing, hand the chunk straight back to
 * hold_for_spawn_reply(), and spin. Order within the list is arrival order
 * and is preserved, which is the whole reason the marker above is held. */
static void release_pending(const char *nspace)
{
    pmix_iof_pending_t *pend, *next;
    pmix_status_t rc;

    PMIX_LIST_FOREACH_SAFE(pend, next, &pmix_globals.iof_pending, pmix_iof_pending_t) {
        if (NULL != nspace && !PMIX_CHECK_NSPACE(pend->name.nspace, nspace)) {
            continue;
        }
        pmix_list_remove_item(&pmix_globals.iof_pending, &pend->super);
        pmix_globals.iof_pending_bytes -= pend->bo.size;
        rc = write_output(&pend->name, pend->stream, &pend->bo, false, true);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        PMIX_RELEASE(pend);
    }
}

void pmix_iof_release_pending(const char *nspace)
{
    release_pending(nspace);
}

void pmix_iof_spawn_begin(bool files)
{
    if (files) {
        atomic_fetch_add_explicit(&pmix_globals.file_spawns_in_flight, 1, memory_order_seq_cst);
    }
    atomic_fetch_add_explicit(&pmix_globals.spawns_in_flight, 1, memory_order_seq_cst);
}

/* The last spawn has been answered: nothing is coming that can name a
 * namespace now, so the stand-in has nothing left to stand in for, and
 * whatever is still held belongs to no spawn of ours - write it with the
 * process-wide flags, which is what it would have had all along.
 *
 * Every line of this belongs to the progress thread. The flags are read
 * there whenever output is formatted, and release_pending() walks and
 * empties the very list that thread appends to. */
static void spawn_stand_down(void)
{
    pmix_iof_init_flags(&pmix_globals.spawn_iof_flags);
    pmix_globals.spawn_iof_flags.set = false;
    release_pending(NULL);
}

typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
} pmix_iof_standdown_t;

static void standdown_shift(int sd, short args, void *cbdata)
{
    pmix_iof_standdown_t *sd2 = (pmix_iof_standdown_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    spawn_stand_down();
    PMIX_WAKEUP_THREAD(&sd2->lock);
}

void pmix_iof_spawn_end(bool files)
{
    /* on the stack because we wait for it - the one shape in which a
     * caddy may live there */
    pmix_iof_standdown_t sd;

    if (files) {
        atomic_fetch_sub_explicit(&pmix_globals.file_spawns_in_flight, 1, memory_order_seq_cst);
    }
    /* fetch_sub returns the value before the subtraction */
    if (1 < atomic_fetch_sub_explicit(&pmix_globals.spawns_in_flight, 1,
                                      memory_order_seq_cst)) {
        return;
    }
    /* That was the last one, so the stand-down below is ours to run - but
     * not necessarily here. The reply handler that normally gets here is
     * on the progress thread; PMIx_Spawn_nb's send-failure path is on the
     * application's, and running the stand-down from there would walk a
     * list the progress thread appends to. */
    if (pmix_progress_thread_is_current() ||
        NULL == pmix_globals.evbase ||
        pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        /* we are that thread, or there is nobody to race with */
        spawn_stand_down();
        return;
    }
    PMIX_CONSTRUCT_LOCK(&sd.lock);
    PMIX_THREADSHIFT(&sd, standdown_shift);
    PMIX_WAIT_THREAD(&sd.lock);
    PMIX_DESTRUCT_LOCK(&sd.lock);
}

/* A job's output files are made as their writer's user at names the job
 * chose, so the writer has to be the job's owner. The job's access list says
 * who may have its output, not whose files it may name */
bool pmix_iof_writer_is_owner(pmix_namespace_t *nptr, const pmix_peer_t *writer)
{
    pmix_iof_perms_t op;

    output_perms(nptr, &op);
    return NULL != writer->info && writer->info->uid == op.owner;
}

/* Are this job's output files ours to write? Not when the job names
 * another process as their writer (PMIX_IOF_FILE_WRITER) - that process
 * is sent them and writes them as itself. Nor when we cannot create them
 * as the job's owner: only the owner, or root acting as the owner, may.
 * That case is reported once, and the job's files are then left alone. */
static bool files_are_ours(pmix_namespace_t *nptr)
{
    pmix_iof_perms_t op;

    if (nptr->iof_flags.writer_given &&
        !PMIX_CHECK_NAMES(&nptr->iof_flags.writer, &pmix_globals.myid)) {
        return false;
    }
    if (nptr->files_refused) {
        return false;
    }
    output_perms(nptr, &op);
    if (0 != geteuid() && geteuid() != op.owner) {
        char *msg;

        nptr->files_refused = true;
        /* under the job's namespace, as output_not_opened() does: the
         * duplicate suppression counts per namespace, and under our own
         * every job after the first would be folded into one summary */
        msg = pmix_show_help_string("help-pmix-server.txt", "iof-files-not-owner", true,
                                    nptr->nspace, (unsigned long) op.owner,
                                    (unsigned long) geteuid());
        if (NULL != msg) {
            pmix_show_help_norender(nptr->nspace, "help-pmix-server.txt",
                                    "iof-files-not-owner", msg);
            free(msg);
        }
        return false;
    }
    return true;
}

/* A server told a job's output-file directives at registration says
 * then whether it can write them, rather than when the job's first
 * output arrives: the notice goes out before the job runs, so it reaches
 * whoever started the job ahead of the job's end. files_are_ours()
 * reports once per job, so the check on the output path adds nothing */
void pmix_iof_check_job_files(pmix_namespace_t *nptr)
{
    if (NULL == nptr || !nptr->iof_flags.set) {
        return;
    }
    if (NULL != nptr->iof_flags.directory || NULL != nptr->iof_flags.file) {
        (void) files_are_ours(nptr);
    }
}

/* Give a job we were sent file directives for the files, on top of its
 * other flags. We write them as ourselves - see PMIX_IOF_FILE_WRITER */
void pmix_iof_apply_forwarded_files(pmix_namespace_t *nptr)
{
    pmix_iof_flags_t *fwd = &nptr->fwd_files;

    if (!fwd->set) {
        return;
    }
    free(nptr->iof_flags.file);
    nptr->iof_flags.file = NULL;
    free(nptr->iof_flags.directory);
    nptr->iof_flags.directory = NULL;
    if (NULL != fwd->file) {
        nptr->iof_flags.file = strdup(fwd->file);
    }
    if (NULL != fwd->directory) {
        nptr->iof_flags.directory = strdup(fwd->directory);
    }
    if (NULL == nptr->iof_flags.file && NULL == nptr->iof_flags.directory) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
    }
    nptr->iof_flags.pattern = fwd->pattern;
    nptr->iof_flags.nocopy = fwd->nocopy;
    nptr->iof_flags.quiet = fwd->quiet;
    if (fwd->merge) {
        nptr->iof_flags.merge = true;
    }
    /* writing the files is local output, whatever a file-only spawn
     * reply said about the terminal - nocopy still decides that */
    nptr->iof_flags.local_output = true;
    nptr->iof_flags.local_output_given = true;
    nptr->iof_flags.set = true;
}

/* Record the file directives the server sent with a job's output, which
 * it does only to the job's file writer. Called by a tool for every chunk
 * it is forwarded; only the first that carries them counts */
void pmix_iof_record_forwarded_files(const pmix_proc_t *source, const pmix_info_t *info,
                                     size_t ninfo)
{
    pmix_namespace_t *nptr = NULL, *ns;
    pmix_iof_flags_t fwd;
    bool mine = false;
    size_t n;

    if (NULL == info || 0 == ninfo) {
        return;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_IOF_FILE_WRITER) &&
            PMIX_PROC == info[n].value.type && NULL != info[n].value.data.proc &&
            PMIX_CHECK_NAMES(info[n].value.data.proc, &pmix_globals.myid)) {
            mine = true;
            break;
        }
    }
    if (!mine) {
        return;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, source->nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL != nptr && nptr->fwd_files.set) {
        return;
    }
    pmix_iof_init_flags(&fwd);
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_IOF_OUTPUT_TO_FILE) ||
            PMIX_CHECK_KEY(&info[n], PMIX_IOF_OUTPUT_TO_DIRECTORY) ||
            PMIX_CHECK_KEY(&info[n], PMIX_IOF_FILE_PATTERN) ||
            PMIX_CHECK_KEY(&info[n], PMIX_IOF_FILE_ONLY) ||
            PMIX_CHECK_KEY(&info[n], PMIX_IOF_MERGE_STDERR_STDOUT)) {
            pmix_iof_check_flags((pmix_info_t *) &info[n], &fwd);
        } else if (!PMIX_INFO_TRUE(&info[n])) {
            /* a channel sent to us for the files alone */
            if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDOUT)) {
                fwd.quiet |= PMIX_FWD_STDOUT_CHANNEL;
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDERR)) {
                fwd.quiet |= PMIX_FWD_STDERR_CHANNEL;
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_FWD_STDDIAG)) {
                fwd.quiet |= PMIX_FWD_STDDIAG_CHANNEL;
            }
        }
    }
    if (NULL == fwd.file && NULL == fwd.directory) {
        return;
    }
    if (NULL == nptr) {
        /* output can come before the spawn reply that would make this */
        nptr = PMIX_NEW(pmix_namespace_t);
        if (NULL == nptr) {
            free(fwd.file);
            free(fwd.directory);
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
        nptr->nspace = strdup(source->nspace);
        if (NULL == nptr->nspace) {
            free(fwd.file);
            free(fwd.directory);
            PMIX_RELEASE(nptr);
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
    }
    nptr->fwd_files = fwd;
    nptr->fwd_files.set = true;
    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "%s iof: writing the output files of %s - %s %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid), nptr->nspace,
                        (NULL != fwd.directory) ? "directory" : "file",
                        (NULL != fwd.directory) ? fwd.directory : fwd.file);
    /* a job whose flags we already have takes the files now; one whose
     * spawn reply has yet to come takes them with it, and any other when
     * its output is first written */
    if (nptr->iof_flags.set) {
        pmix_iof_apply_forwarded_files(nptr);
    }
}

/* Give a job that names no output files those of the job it inherits its
 * output forwarding from. The name is the same, so what the job's own name
 * is part of is a file of its own, and a name used as it is given
 * (PMIX_IOF_FILE_PATTERN) is the same file, which the two then share. A job
 * of another owner is left without: the files are made as a job's owner,
 * and these are not its owner's to write */
void pmix_iof_inherit_files(pmix_namespace_t *nptr, pmix_namespace_t *parent)
{
    pmix_iof_flags_t *to = &nptr->iof_flags, *from = &parent->iof_flags;
    pmix_iof_perms_t mine, theirs;

    if (NULL != to->file || NULL != to->directory ||
        (NULL == from->file && NULL == from->directory)) {
        return;
    }
    /* an owner we have yet to learn is checked when the job first writes -
     * see check_inherited_files(). A tool knows no owners: it writes as
     * itself, and is sent only what it may have */
    output_perms(nptr, &mine);
    output_perms(parent, &theirs);
    if (PMIX_OWNER_UNKNOWN != nptr->access.source && mine.owner != theirs.owner) {
        return;
    }
    nptr->files_owner = theirs.owner;
    if (NULL == parent->filenames) {
        parent->filenames = pmix_iof_names_new();
        if (NULL == parent->filenames) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
    }
    if (NULL != from->file) {
        to->file = strdup(from->file);
    }
    if (NULL != from->directory) {
        to->directory = strdup(from->directory);
    }
    if (NULL == to->file && NULL == to->directory) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    if (!to->set) {
        /* nothing else said how to format it */
        take_format(to, &pmix_globals.iof_flags);
    }
    to->pattern = from->pattern;
    to->nocopy = from->nocopy;
    to->quiet |= from->quiet;
    to->local_output = true;
    to->local_output_given = true;
    to->files_inherited = true;
    pmix_iof_names_release(nptr->filenames);
    pmix_iof_names_retain(parent->filenames);
    nptr->filenames = parent->filenames;
}

/* The owner of a job can be learned after the job is registered, from its
 * first client. If it turns out not to be the owner of the files the job
 * inherited, the job goes without them. One that is still not known when
 * the job writes is taken to be our own user, here as when the files are
 * opened - see output_perms() */
static void check_inherited_files(pmix_namespace_t *nptr)
{
    pmix_iof_perms_t op;

    if (!nptr->iof_flags.files_inherited) {
        return;
    }
    output_perms(nptr, &op);
    if (op.owner == nptr->files_owner) {
        return;
    }
    free(nptr->iof_flags.file);
    nptr->iof_flags.file = NULL;
    free(nptr->iof_flags.directory);
    nptr->iof_flags.directory = NULL;
    nptr->iof_flags.files_inherited = false;
    nptr->iof_flags.local_output_given = false;
    nptr->iof_flags.nocopy = true;
    pmix_iof_names_release(nptr->filenames);
    nptr->filenames = NULL;
}

/* The same for a tool, with a job it was told about by its output: the
 * files of the nearest ancestor that it knows. A channel that ancestor has
 * for its files alone is for the files alone here too */
static void inherit_forwarded_files(pmix_namespace_t *nptr)
{
    pmix_namespace_t *ns, *anc = nptr, *parent;
    int depth;

    for (depth = 0; depth < PMIX_IOF_MAX_ANCESTRY && anc->fwd_parent_given; depth++) {
        parent = NULL;
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (PMIX_CHECK_NSPACE(ns->nspace, anc->fwd_parent.nspace)) {
                parent = ns;
                break;
            }
        }
        if (NULL == parent || parent == nptr) {
            return;
        }
        if (parent->iof_flags.set) {
            /* it has its files, inherited or not */
            nptr->iof_flags.quiet |= parent->iof_flags.quiet;
            pmix_iof_inherit_files(nptr, parent);
            return;
        }
        anc = parent;
    }
}

/* The host a process of an inherited job runs on, which its server sends
 * with the first of the process's output: kept with what else we know of
 * the job, where the formatting and file names look for it */
void pmix_iof_record_source_host(const pmix_proc_t *source, const pmix_info_t *info,
                                 size_t ninfo)
{
    pmix_status_t rc;
    pmix_kval_t *kv;
    size_t n;

    for (n = 0; NULL != info && n < ninfo; n++) {
        if (!PMIX_CHECK_KEY(&info[n], PMIX_HOSTNAME) || PMIX_STRING != info[n].value.type ||
            NULL == info[n].value.data.string) {
            continue;
        }
        PMIX_KVAL_NEW(kv, PMIX_HOSTNAME);
        if (NULL == kv || NULL == kv->value) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        } else {
            rc = PMIx_Value_xfer(kv->value, &info[n].value);
            if (PMIX_SUCCESS == rc) {
                PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, source, PMIX_INTERNAL, kv);
            }
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
        }
        if (NULL != kv) {
            PMIX_RELEASE(kv);
        }
        return;
    }
}

/* Record what a server sent about a job's formatting with the first of its
 * output to reach us (PMIX_IOF_JOB_DIRECTIVES): the directives the job was
 * registered with, and the job whose formatting it inherits. Called by a
 * tool for every chunk it is forwarded; only the first that carries them
 * counts.
 *
 * Nothing is resolved here. A reply to a spawn of ours may still be coming
 * for this job, and is the better answer - it carries what we asked for,
 * and whether we are to write the output at all - and the job it inherits
 * from may not be formatted yet either. write_output() puts it together,
 * and only where it would otherwise have fallen back to stand_in_flags(). */
void pmix_iof_record_job_directives(const pmix_proc_t *source, const pmix_info_t *info,
                                    size_t ninfo)
{
    pmix_namespace_t *nptr = NULL, *ns;
    pmix_info_t *dirs = NULL, *keep = NULL;
    pmix_proc_t parent;
    bool parent_given = false;
    size_t n, ndirs = 0, nkeep = 0;
    uint32_t size = 0;

    if (NULL == info || 0 == ninfo) {
        return;
    }
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_IOF_JOB_DIRECTIVES) &&
            PMIX_DATA_ARRAY == info[n].value.type &&
            NULL != info[n].value.data.darray &&
            PMIX_INFO == info[n].value.data.darray->type &&
            NULL != info[n].value.data.darray->array) {
            dirs = (pmix_info_t *) info[n].value.data.darray->array;
            ndirs = info[n].value.data.darray->size;
            break;
        }
    }
    if (NULL == dirs) {
        return;
    }
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, source->nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL != nptr && nptr->fwd_told) {
        return;
    }
    for (n = 0; n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&dirs[n], PMIX_PARENT_ID)) {
            /* a job is not its own ancestor */
            if (PMIX_PROC == dirs[n].value.type && NULL != dirs[n].value.data.proc &&
                !PMIX_CHECK_NSPACE(dirs[n].value.data.proc->nspace, source->nspace)) {
                PMIX_XFER_PROCID(&parent, dirs[n].value.data.proc);
                parent_given = true;
            }
        } else if (PMIX_CHECK_KEY(&dirs[n], PMIX_JOB_SIZE)) {
            (void) PMIx_Value_get_number(&dirs[n].value, &size, PMIX_UINT32);
        } else if (is_jobdir_key(dirs[n].key)) {
            /* only the formatting directives: the sender is our server,
             * but a file name here is not one we were asked to write to */
            ++nkeep;
        }
    }
    if (0 == nkeep && !parent_given) {
        return;
    }
    if (0 < nkeep) {
        keep = PMIx_Info_create(nkeep);
        if (NULL == keep) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
        nkeep = 0;
        for (n = 0; n < ndirs; n++) {
            if (is_jobdir_key(dirs[n].key)) {
                PMIx_Info_xfer(&keep[nkeep++], &dirs[n]);
            }
        }
    }
    if (NULL == nptr) {
        /* the usual case: a job we did not spawn, so nothing else has
         * told us of it */
        nptr = PMIX_NEW(pmix_namespace_t);
        if (NULL == nptr) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            if (NULL != keep) {
                PMIx_Info_free(keep, nkeep);
            }
            return;
        }
        nptr->nspace = strdup(source->nspace);
        if (NULL == nptr->nspace) {
            PMIX_RELEASE(nptr);
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            if (NULL != keep) {
                PMIx_Info_free(keep, nkeep);
            }
            return;
        }
        pmix_list_append(&pmix_globals.nspaces, &nptr->super);
    }
    if (0 == nptr->nprocs) {
        /* for the width of a rank in the names of its files */
        nptr->nprocs = size;
    }
    nptr->fwd_dirs = keep;
    nptr->nfwd_dirs = nkeep;
    if (parent_given) {
        PMIX_XFER_PROCID(&nptr->fwd_parent, &parent);
        nptr->fwd_parent_given = true;
    }
    nptr->fwd_told = true;
    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "%s iof: %s has %u formatting directives of its own%s%s",
                        PMIX_NAME_PRINT(&pmix_globals.myid), nptr->nspace, (unsigned) nkeep,
                        parent_given ? " and inherits from " : "",
                        parent_given ? parent.nspace : "");
}

/* The formatting half of a set of flags - what PMIX_IOF_JOB_DIRECTIVES
 * carries, and what a spawned job inherits. Where its output goes is not
 * part of it */
static void take_format(pmix_iof_flags_t *to, const pmix_iof_flags_t *from)
{
    to->tag = from->tag;
    to->tag_detailed = from->tag_detailed;
    to->tag_fullname = from->tag_fullname;
    to->rank = from->rank;
    to->timestamp = from->timestamp;
    to->xml = from->xml;
    to->merge = from->merge;
    to->raw = from->raw;
    to->set = true;
}

/* Lay over "flags" the formatting of a job we were told about with its
 * output: its nearest ancestor's that we know, then its own directives,
 * one key at a time. A job we format already - one we spawned, or one
 * resolved here before - answers for itself. */
static void forwarded_format(pmix_namespace_t *nptr, pmix_iof_flags_t *flags, int depth)
{
    pmix_namespace_t *ns, *parent = NULL;
    size_t n;

    if (nptr->iof_flags.set) {
        take_format(flags, &nptr->iof_flags);
        return;
    }
    if (nptr->fwd_parent_given && depth < PMIX_IOF_MAX_ANCESTRY) {
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (PMIX_CHECK_NSPACE(ns->nspace, nptr->fwd_parent.nspace)) {
                parent = ns;
                break;
            }
        }
        if (NULL != parent && parent != nptr) {
            forwarded_format(parent, flags, depth + 1);
        }
    }
    for (n = 0; n < nptr->nfwd_dirs; n++) {
        pmix_iof_check_flags(&nptr->fwd_dirs[n], flags);
    }
}

/* The file directives for the job's file writer, appended to "info" when
 * this chunk is the first of the job's output to go to it. Returns the
 * job when they were, for the caller to mark them sent once they are */
static pmix_namespace_t *add_writer_directives(const pmix_proc_t *source, pmix_iof_req_t *req,
                                               const pmix_info_t *info, size_t ninfo,
                                               pmix_info_t **xinfo, size_t *nxinfo)
{
    pmix_namespace_t *nptr = NULL, *ns;
    pmix_peer_t *peer = req->requestor;
    pmix_iof_channel_t shown;
    pmix_info_t *out;
    size_t n, m;
    bool flag;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, source->nspace)) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr || !nptr->iof_flags.writer_given || nptr->writer_told ||
        (NULL == nptr->iof_flags.file && NULL == nptr->iof_flags.directory) ||
        !PMIX_CHECK_NAMES(&nptr->iof_flags.writer, &peer->info->pname)) {
        return NULL;
    }
    /* the writer creates the files as itself, at names the job chose */
    if (!pmix_iof_writer_is_owner(nptr, peer)) {
        return NULL;
    }
    /* a channel that is not to be forwarded is sent for the files alone */
    shown = req->inherited ? pmix_server_iof_inherit_mask(nptr->nspace) : req->channels;
    out = PMIx_Info_create(ninfo + 9);
    if (NULL == out) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return NULL;
    }
    for (n = 0; n < ninfo; n++) {
        PMIx_Info_xfer(&out[n], &info[n]);
    }
    m = ninfo;
    PMIx_Info_load(&out[m++], PMIX_IOF_FILE_WRITER, &nptr->iof_flags.writer, PMIX_PROC);
    if (NULL != nptr->iof_flags.directory) {
        PMIx_Info_load(&out[m++], PMIX_IOF_OUTPUT_TO_DIRECTORY, nptr->iof_flags.directory,
                       PMIX_STRING);
    }
    if (NULL != nptr->iof_flags.file) {
        PMIx_Info_load(&out[m++], PMIX_IOF_OUTPUT_TO_FILE, nptr->iof_flags.file, PMIX_STRING);
    }
    PMIx_Info_load(&out[m++], PMIX_IOF_FILE_PATTERN, &nptr->iof_flags.pattern, PMIX_BOOL);
    PMIx_Info_load(&out[m++], PMIX_IOF_FILE_ONLY, &nptr->iof_flags.nocopy, PMIX_BOOL);
    PMIx_Info_load(&out[m++], PMIX_IOF_MERGE_STDERR_STDOUT, &nptr->iof_flags.merge, PMIX_BOOL);
    flag = (0 != (shown & PMIX_FWD_STDOUT_CHANNEL));
    PMIx_Info_load(&out[m++], PMIX_FWD_STDOUT, &flag, PMIX_BOOL);
    flag = (0 != (shown & PMIX_FWD_STDERR_CHANNEL));
    PMIx_Info_load(&out[m++], PMIX_FWD_STDERR, &flag, PMIX_BOOL);
    flag = (0 != (shown & PMIX_FWD_STDDIAG_CHANNEL));
    PMIx_Info_load(&out[m++], PMIX_FWD_STDDIAG, &flag, PMIX_BOOL);
    *xinfo = out;
    *nxinfo = m;
    return nptr;
}

/* The output formatting directives that travel with a job's output as
 * PMIX_IOF_JOB_DIRECTIVES: what is looked up in the job's registration,
 * and the name it is sent under. A host may have used a deprecated name,
 * which a recipient of another version need not know. File directives are
 * not among them - they go only to the job's file writer, above, and say
 * where the output goes rather than how it looks. */
static const struct {
    const char *key;
    const char *sendas;
} jobdir_keys[] = {
    {PMIX_IOF_TAG_OUTPUT, PMIX_IOF_TAG_OUTPUT},
    {PMIX_TAG_OUTPUT, PMIX_IOF_TAG_OUTPUT},
    {PMIX_IOF_TAG_DETAILED_OUTPUT, PMIX_IOF_TAG_DETAILED_OUTPUT},
    {PMIX_IOF_TAG_FULLNAME_OUTPUT, PMIX_IOF_TAG_FULLNAME_OUTPUT},
    {PMIX_IOF_RANK_OUTPUT, PMIX_IOF_RANK_OUTPUT},
    {PMIX_IOF_TIMESTAMP_OUTPUT, PMIX_IOF_TIMESTAMP_OUTPUT},
    {PMIX_TIMESTAMP_OUTPUT, PMIX_IOF_TIMESTAMP_OUTPUT},
    {PMIX_IOF_XML_OUTPUT, PMIX_IOF_XML_OUTPUT},
    {PMIX_IOF_MERGE_STDERR_STDOUT, PMIX_IOF_MERGE_STDERR_STDOUT},
    {PMIX_MERGE_STDERR_STDOUT, PMIX_IOF_MERGE_STDERR_STDOUT},
    {PMIX_IOF_OUTPUT_RAW, PMIX_IOF_OUTPUT_RAW},
    {NULL, NULL}
};

/* Add to "list" the formatting directives a job was registered with, under
 * the names they are sent by. Returns how many there were */
static size_t get_job_directives(const char *nspace, void *list)
{
    pmix_cb_t cb;
    pmix_info_t optional;
    pmix_kval_t *kv;
    pmix_proc_t wild;
    pmix_status_t rc;
    size_t n, nfound = 0;

    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_LOAD_PROCID(&wild, nspace, PMIX_RANK_WILDCARD);
    for (n = 0; NULL != jobdir_keys[n].key; n++) {
        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        cb.proc = &wild;
        cb.key = (char *) jobdir_keys[n].key;
        cb.info = &optional;
        cb.ninfo = 1;
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
        if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
            kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
            if (NULL != kv && kv != (pmix_kval_t *) pmix_list_get_end(&cb.kvs) &&
                NULL != kv->value) {
                /* passed on as the host gave it: whoever reads it does so
                 * with the same rules a registration is read with */
                rc = PMIx_Info_list_add_value(list, jobdir_keys[n].sendas, kv->value);
                if (PMIX_SUCCESS == rc) {
                    ++nfound;
                } else {
                    PMIX_ERROR_LOG(rc);
                }
            }
        }
        PMIX_DESTRUCT(&cb);
    }
    PMIX_INFO_DESTRUCT(&optional);
    return nfound;
}

/* The server's counterpart of forwarded_format(), for a job whose output
 * this server writes: its parent's formatting, with the directives the job
 * was registered with laid over it, one key at a time */
void pmix_iof_inherit_format(pmix_namespace_t *nptr, const pmix_namespace_t *parent)
{
    pmix_data_array_t darray;
    pmix_info_t *info;
    pmix_status_t rc;
    void *list;
    size_t n;

    if (!nptr->iof_flags.fwd_given) {
        /* a channel the parent turned off is off here too */
        nptr->iof_flags.quiet |= parent->iof_flags.quiet;
        if (parent->iof_flags.fwd_given) {
            nptr->iof_flags.quiet |= PMIX_FWD_ALL_CHANNELS & ~parent->iof_flags.fwd;
        }
    }
    if (!parent->iof_flags.set) {
        /* it is written as any job is, and so is its child */
        return;
    }
    list = PMIx_Info_list_start();
    if (NULL == list) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        return;
    }
    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 0, PMIX_INFO);
    if (0 < get_job_directives(nptr->nspace, list)) {
        rc = PMIx_Info_list_convert(list, &darray);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            PMIx_Info_list_release(list);
            return;
        }
    }
    PMIx_Info_list_release(list);
    take_format(&nptr->iof_flags, &parent->iof_flags);
    info = (pmix_info_t *) darray.array;
    for (n = 0; n < darray.size; n++) {
        pmix_iof_check_flags(&info[n], &nptr->iof_flags);
    }
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
}

static bool is_jobdir_key(const char *key)
{
    size_t n;

    for (n = 0; NULL != jobdir_keys[n].key; n++) {
        if (PMIx_Check_key(key, jobdir_keys[n].sendas)) {
            return true;
        }
    }
    return false;
}

static uint32_t job_size(const char *nspace)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, nspace)) {
            return ns->nprocs;
        }
    }
    return 0;
}

/* What "source"'s job is to look like, appended to "info" as
 * PMIX_IOF_JOB_DIRECTIVES when this chunk is the first of the job's output
 * to go to this request's recipient: the formatting directives the job was
 * registered with, and - when the recipient has it only because the job
 * inherited a subscription of theirs - the process whose subscription it
 * was, as PMIX_PARENT_ID, and the job's size, which a file name can depend
 * on.
 *
 * This is what gets a spawned job's formatting to the launcher of the job
 * that spawned it. The spawn request went from the parent to its local
 * server and on into the host; the launcher never saw it, and is handed
 * the child's output only because it inherited the parent's subscription.
 *
 * The two halves come from different places, and that is deliberate. The
 * job's own directives can only have come from the host: it is the one
 * party that saw the spawn and registers the job here. Inheriting the
 * parent's formatting needs nothing from the host at all - the recipient
 * already formats the parent, whether it spawned it or was told about it
 * this same way, so naming the parent is enough. That keeps the promise
 * PMIx_Spawn makes ("the same formatting") ours to keep, rather than a
 * policy every host would have to implement.
 *
 * Returns true when this is that first chunk, for the caller to record the
 * recipient as told once the chunk has gone - whether or not there was
 * anything to tell. *yinfo is set only when there was. */
static bool add_job_directives(const pmix_proc_t *source, pmix_iof_req_t *req,
                               const pmix_info_t *info, size_t ninfo,
                               pmix_info_t **yinfo, size_t *nyinfo)
{
    pmix_status_t rc;
    pmix_data_array_t darray;
    pmix_info_t *out;
    void *list;
    size_t n, nfound;
    uint32_t size;

    *yinfo = NULL;
    *nyinfo = 0;
    if (0 <= PMIx_Argv_idx(req->jobdirs_sent, source->nspace)) {
        return false;
    }

    list = PMIx_Info_list_start();
    if (NULL == list) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        /* not recorded as told, so the next chunk tries again */
        return false;
    }
    nfound = get_job_directives(source->nspace, list);

    if (req->inherited && 0 < req->nprocs &&
        PMIX_CHECK_NSPACE(req->procs[0].nspace, source->nspace)) {
        rc = PMIx_Info_list_add(list, PMIX_PARENT_ID, &req->inherited_from, PMIX_PROC);
        if (PMIX_SUCCESS == rc) {
            ++nfound;
            size = job_size(source->nspace);
            rc = PMIx_Info_list_add(list, PMIX_JOB_SIZE, &size, PMIX_UINT32);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
    }

    if (0 == nfound) {
        PMIx_Info_list_release(list);
        return true;
    }
    PMIX_DATA_ARRAY_CONSTRUCT(&darray, 0, PMIX_INFO);
    rc = PMIx_Info_list_convert(list, &darray);
    PMIx_Info_list_release(list);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        return false;
    }
    out = PMIx_Info_create(ninfo + 1);
    if (NULL == out) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        return false;
    }
    for (n = 0; n < ninfo; n++) {
        PMIx_Info_xfer(&out[n], &info[n]);
    }
    PMIx_Info_load(&out[ninfo], PMIX_IOF_JOB_DIRECTIVES, &darray, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&darray);
    pmix_output_verbose(2, pmix_server_globals.iof_output,
                        "%s iof: sending the formatting directives of %s to %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid), source->nspace,
                        PMIX_PNAME_PRINT(&req->requestor->info->pname));
    *yinfo = out;
    *nyinfo = ninfo + 1;
    return true;
}

/* The host "source" runs on, appended to "info" when this chunk is the
 * first of its output to go to this request's recipient, which has the job
 * only because it inherited a subscription and so holds nothing else about
 * it. Returns true if this is the first, whether or not we know the host */
static bool add_source_host(const pmix_proc_t *source, pmix_iof_req_t *req,
                            const pmix_info_t *info, size_t ninfo,
                            pmix_info_t **zinfo, size_t *nzinfo)
{
    pmix_info_t *out;
    char *host;
    size_t n;

    if (!req->inherited || !PMIX_RANK_IS_VALID(source->rank) ||
        (NULL != req->hosts_sent &&
         pmix_bitmap_is_set_bit(req->hosts_sent, (int) source->rank))) {
        return false;
    }
    host = source_hostname(source);
    if (NULL == host) {
        return true;
    }
    out = PMIx_Info_create(ninfo + 1);
    if (NULL == out) {
        PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
        free(host);
        return false;
    }
    for (n = 0; n < ninfo; n++) {
        PMIx_Info_xfer(&out[n], &info[n]);
    }
    PMIx_Info_load(&out[ninfo], PMIX_HOSTNAME, host, PMIX_STRING);
    free(host);
    *zinfo = out;
    *nzinfo = ninfo + 1;
    return true;
}

static void source_host_sent(pmix_iof_req_t *req, pmix_rank_t rank)
{
    if (NULL == req->hosts_sent) {
        req->hosts_sent = PMIX_NEW(pmix_bitmap_t);
        if (NULL == req->hosts_sent) {
            return;
        }
        if (PMIX_SUCCESS != pmix_bitmap_init(req->hosts_sent, 64)) {
            PMIX_RELEASE(req->hosts_sent);
            req->hosts_sent = NULL;
            return;
        }
    }
    (void) pmix_bitmap_set_bit(req->hosts_sent, (int) rank);
}

/* The body of pmix_iof_write_output(). "may_hold" is false only when the
 * caller is the pending cache draining itself, which must not be handed its
 * own output back - see release_pending(). "terminal" is false when only the
 * job's output files are to be written, not our own stdout and stderr - see
 * pmix_iof_write_output_files(). */
static pmix_status_t write_output(const pmix_proc_t *name,
                                  pmix_iof_channel_t stream,
                                  const pmix_byte_object_t *bo,
                                  bool may_hold, bool terminal)
{
    pmix_status_t rc;
    size_t n, start;
    pmix_byte_object_t bopass;
    pmix_iof_write_event_t *channel;
    pmix_iof_flags_t myflags;
    pmix_namespace_t *nptr, *ns;
    bool outputio;
    bool copystdout = false;
    bool copystderr = false;
    pmix_iof_sink_t *sink;
    pmix_iof_residual_t *res;
    char *inputdata;
    size_t inputsize;
    bool copied;
    bool skipfiles = false;
    bool unopened = false;

    /* stdin doesn't come thru here*/
    if (PMIX_FWD_STDIN_CHANNEL & stream) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* find the nspace for this source */
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t)
    {
        if (0 == strcmp(ns->nspace, name->nspace)) {
            nptr = ns;
            break;
        }
    }

    channel = NULL;
    /* default outputio to our flag */
    outputio = pmix_globals.iof_flags.local_output;

    /* Nothing on the namespace says how this output is to be formatted, or
     * even whether we are meant to write it at all. If a spawn of ours is
     * still unanswered, its reply will say - and that is an exact answer
     * where stand_in_flags() below is a guess that cannot tell two
     * concurrent spawns apart. So hold the bytes for it rather than
     * committing to a format now. */
    if (may_hold && (NULL == nptr || !nptr->iof_flags.set) &&
        hold_for_spawn_reply(name, stream, bo)) {
        return PMIX_SUCCESS;
    }

    if (NULL != nptr) {
        check_inherited_files(nptr);
        /* we were sent this job's directives - its formatting, its files
         * to write, or both - but no spawn reply of ours describes it: a
         * job we did not spawn ourselves. It is formatted as it asked, if
         * its server told us how, else as any such job is; and goes to the
         * files too */
        if (!nptr->iof_flags.set && (nptr->fwd_told || nptr->fwd_files.set)) {
            myflags = stand_in_flags(&outputio);
            myflags.file = NULL;
            myflags.directory = NULL;
            if (nptr->fwd_told) {
                forwarded_format(nptr, &myflags, 0);
            }
            nptr->iof_flags = myflags;
            pmix_iof_apply_forwarded_files(nptr);
            inherit_forwarded_files(nptr);
        }
        if (0 != (stream & nptr->iof_flags.quiet)) {
            terminal = false;
        }
        if (nptr->iof_flags.set) {
            if (nptr->iof_flags.local_output_given) {
                outputio = nptr->iof_flags.local_output;
            }
            if ((NULL != nptr->iof_flags.directory || NULL != nptr->iof_flags.file) &&
                !files_are_ours(nptr)) {
                /* What the files turned on, we leave off: only the copy
                 * to our own stdout the job would have had alongside
                 * them is written here */
                skipfiles = true;
                outputio = pmix_globals.iof_flags.local_output && !nptr->iof_flags.nocopy;
            }
            if (!outputio) {
                return PMIX_SUCCESS;
            }
            /* do we need an IOF channel for this source? */
            if (skipfiles) {
                /* no - the default channel below */
            } else if (NULL != nptr->iof_flags.directory) {
                /* see if we already have one */
                PMIX_LIST_FOREACH(sink, &nptr->sinks, pmix_iof_sink_t) {
                    if (sink->name.rank == name->rank &&
                        ((stream & sink->tag) || nptr->iof_flags.merge)) {
                        if (sink->unopened) {
                            /* tried already - see output_not_opened() */
                            unopened = true;
                        } else {
                            channel = &sink->wev;
                        }
                        break;
                    }
                }
                if (NULL == channel && !unopened) {
                    /* need to set this one up */
                    channel = pmix_iof_setup(nptr, name->rank, stream);
                    if (NULL == channel) {
                        return PMIX_ERR_IOF_FAILURE;
                    }
                }
                if (NULL == channel) {
                    /* the file could not be opened, and that has been
                     * reported: as for files that are not ours, only
                     * the copy to our own stdout is written */
                    outputio = pmix_globals.iof_flags.local_output && !nptr->iof_flags.nocopy;
                } else if (terminal && !nptr->iof_flags.nocopy &&
                           pmix_globals.iof_flags.local_output) {
                    if (PMIX_FWD_STDOUT_CHANNEL & stream) {
                        copystdout = true;
                    } else {
                        copystderr = true;
                    }
                }
            } else if (NULL != nptr->iof_flags.file) {
                /* see if we already have one - we reuse the same sink for
                 * all streams */
                PMIX_LIST_FOREACH(sink, &nptr->sinks, pmix_iof_sink_t) {
                    if (sink->name.rank == name->rank &&
                        ((stream & sink->tag) || nptr->iof_flags.merge)) {
                        if (sink->unopened) {
                            /* tried already - see output_not_opened() */
                            unopened = true;
                        } else {
                            channel = &sink->wev;
                        }
                        break;
                    }
                }
                if (NULL == channel && !unopened) {
                    /* need to set this one up */
                    channel = pmix_iof_setup(nptr, name->rank, stream);
                    if (NULL == channel) {
                        return PMIX_ERR_IOF_FAILURE;
                    }
                }
                if (NULL == channel) {
                    /* the file could not be opened, and that has been
                     * reported: as for files that are not ours, only
                     * the copy to our own stdout is written */
                    outputio = pmix_globals.iof_flags.local_output && !nptr->iof_flags.nocopy;
                } else if (terminal && !nptr->iof_flags.nocopy &&
                           pmix_globals.iof_flags.local_output) {
                    if (PMIX_FWD_STDOUT_CHANNEL & stream) {
                        copystdout = true;
                    } else {
                        copystderr = true;
                    }
                }
            }
            myflags = nptr->iof_flags;
        } else {
            myflags = stand_in_flags(&outputio);
        }
    } else {
        myflags = stand_in_flags(&outputio);
    }

    if (!outputio) {
        return PMIX_SUCCESS;
    }

    if (NULL == channel) {
        /* what is left is our own stdout or stderr */
        if (!terminal) {
            return PMIX_SUCCESS;
        }
        if (PMIX_FWD_STDOUT_CHANNEL & stream) {
            channel = &pmix_client_globals.iof_stdout.wev;
        } else {
            if (!myflags.merge) {
                channel = &pmix_client_globals.iof_stderr.wev;
            } else {
                channel = &pmix_client_globals.iof_stdout.wev;
            }
        }
    }

    pmix_output_verbose(1, pmix_client_globals.iof_output,
                         "%s write:output setting up to write %lu bytes to %s for %s on fd %d",
                         PMIX_NAME_PRINT(&pmix_globals.myid), (unsigned long) bo->size,
                         PMIx_IOF_channel_string(stream), PMIX_NAME_PRINT(name),
                         (NULL == channel) ? -1 : channel->fd);

    /* zero bytes can just be passed along - but not before anything we
     * were holding back for the last, still-unterminated line, as this
     * is the end of the stream and there will be no later chunk to
     * complete it */
    if (0 == bo->size) {
        flush_residual(name, stream);
        rc = write_output_line(name, channel, &myflags, stream,
                               false, false, bo);
        return rc;
    }

    if (myflags.raw) {
        rc = write_output_line(name, channel, &myflags, stream,
                               copystdout, copystderr, bo);
        return rc;

    } else {

        /* see if we have some residual for this name/stream */
        inputdata = bo->bytes;
        inputsize = bo->size;
        copied = false;
        PMIX_LIST_FOREACH(res, &pmix_server_globals.iof_residuals, pmix_iof_residual_t) {
            if (PMIX_CHECK_PROCID(name, &res->name) && (stream & res->stream)) {
                /* we need to pre-pend the residual data to the new
                 * data so any lines can be completed */
                inputdata = (char*)malloc(inputsize + res->bo.size);
                if (NULL == inputdata) {
                    /* the residual stays where it is - the next chunk from
                     * this source gets another chance to complete the line,
                     * which is better than dropping either half of it */
                    PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                    return PMIX_ERR_NOMEM;
                }
                memcpy(inputdata, res->bo.bytes, res->bo.size);
                memcpy(&inputdata[res->bo.size], bo->bytes, bo->size);
                inputsize += res->bo.size;
                copied = true;
                pmix_list_remove_item(&pmix_server_globals.iof_residuals, &res->super);
                PMIX_RELEASE(res);
                break;
            }
        }

        /* search the input data stream for '\n' */
        start = 0;
        for (n=0; n < inputsize; n++) {
            if ('\n' == inputdata[n]) {
                bopass.bytes = &inputdata[start];
                bopass.size = n - start + 1;
                rc = write_output_line(name, channel, &myflags, stream,
                                       copystdout, copystderr, &bopass);
                if (PMIX_SUCCESS != rc) {
                    if (copied) {
                        free(inputdata);
                    }
                    return rc;
                }
                start = n + 1;
            }
        }

        if (start < inputsize &&
            inputsize - start >= pmix_globals.iof_max_partial_line) {
            /* the line has run longer than we will hold - write what
             * there is of it rather than keep waiting for its end */
            bopass.bytes = &inputdata[start];
            bopass.size = inputsize - start;
            rc = write_output_line(name, channel, &myflags, stream,
                                   copystdout, copystderr, &bopass);
            if (copied) {
                free(inputdata);
            }
            return rc;
        }
        if (start < inputsize) {
            /* we have some residual that needs to be cached until
             * the rest of the line is seen */
            res = PMIX_NEW(pmix_iof_residual_t);
            if (NULL == res) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                if (copied) {
                    free(inputdata);
                }
                return PMIX_ERR_NOMEM;
            }
            PMIX_XFER_PROCID(&res->name, name);
            res->channel = channel;
            memcpy(&res->flags, &myflags, sizeof(pmix_iof_flags_t));
            res->stream = stream;
            res->copystdout = copystdout;
            res->copystderr = copystderr;
            res->bo.bytes = (char*)malloc(inputsize - start);
            if (NULL == res->bo.bytes) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_RELEASE(res);
                if (copied) {
                    free(inputdata);
                }
                return PMIX_ERR_NOMEM;
            }
            memcpy(res->bo.bytes, &inputdata[start], inputsize - start);
            res->bo.size = inputsize - start;
            pmix_list_append(&pmix_server_globals.iof_residuals, &res->super);
        }
    }
    if (copied) {
        free(inputdata);
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_iof_write_output(const pmix_proc_t *name,
                                    pmix_iof_channel_t stream,
                                    const pmix_byte_object_t *bo)
{
    return write_output(name, stream, bo, true, true);
}

pmix_status_t pmix_iof_write_output_files(const pmix_proc_t *name,
                                          pmix_iof_channel_t stream,
                                          const pmix_byte_object_t *bo)
{
    return write_output(name, stream, bo, true, false);
}

void pmix_iof_flush_residuals(void)
{
    pmix_status_t rc;
    pmix_iof_residual_t *res, *next;

    /* drain the list as we go, the way flush_sink_residuals does: a
     * residual that has been written must not be written again if this
     * is ever reached twice */
    PMIX_LIST_FOREACH_SAFE(res, next, &pmix_server_globals.iof_residuals, pmix_iof_residual_t) {
        rc = write_output_line(&res->name, res->channel, &res->flags,
                               res->stream, res->copystdout, res->copystderr, &res->bo);
        pmix_list_remove_item(&pmix_server_globals.iof_residuals, &res->super);
        PMIX_RELEASE(res);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            return;
        }
    }
}

static void flush_sink_residuals(pmix_iof_sink_t *sink)
{
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_iof_residual_t *res, *next;
    pmix_list_t *residuals = &pmix_server_globals.iof_residuals;

    PMIX_LIST_FOREACH_SAFE(res, next, residuals, pmix_iof_residual_t) {
        if (res->channel != &sink->wev) {
            continue;
        }
        if (PMIX_SUCCESS == rc) {
            rc = write_output_line(&res->name, res->channel, &res->flags,
                                   res->stream, res->copystdout,
                                   res->copystderr, &res->bo);
            if (PMIX_SUCCESS != rc) {
                PMIX_ERROR_LOG(rc);
            }
        }
        pmix_list_remove_item(residuals, &res->super);
        PMIX_RELEASE(res);
    }
}

void pmix_iof_job_ended(const char *nspace)
{
    pmix_namespace_t *ns;
    pmix_iof_sink_t *sink;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (PMIX_CHECK_NSPACE(ns->nspace, nspace)) {
            PMIX_LIST_FOREACH (sink, &ns->sinks, pmix_iof_sink_t) {
                flush_sink_residuals(sink);
            }
            return;
        }
    }
}

void pmix_iof_close_nspace_sinks(pmix_namespace_t *nptr)
{
    PMIX_LIST_DESTRUCT(&nptr->sinks);
    PMIX_CONSTRUCT(&nptr->sinks, pmix_list_t);
}

void pmix_iof_close_sinks(void)
{
    pmix_namespace_t *ns;

    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        pmix_iof_close_nspace_sinks(ns);
    }
}

/* A write to a sink. One of our own making - a child's stdin pipe, a
 * file - whose reader has gone fails with EPIPE rather than raise
 * SIGPIPE. Our stdout and stderr are the process's, and what a write to
 * them does when their reader goes - "prun | head" - is the process's to
 * decide, so those are written as the process writes them */
static int iof_write(int fd, const char *data, int numbytes)
{
    if (2 < fd) {
        return (int) pmix_fd_write_once_nosigpipe(fd, data, (size_t) numbytes);
    }
    return (int) write(fd, data, numbytes);
}

void pmix_iof_static_dump_output(pmix_iof_sink_t *sink)
{
    bool dump;
    int num_written;
    pmix_iof_write_event_t *wev = &sink->wev;
    pmix_iof_write_output_t *output;

    if (!pmix_list_is_empty(&wev->outputs)) {
        dump = false;
        /* make one last attempt to write this out */
        while (NULL != (output = (pmix_iof_write_output_t *) pmix_list_remove_first(&wev->outputs))) {
            if (!dump && 0 < output->numbytes) {
                num_written = iof_write(wev->fd, output->data, output->numbytes);
                if (output->numbytes > num_written) {
                    /* don't retry - just cleanout the list and dump it */
                    dump = true;
                }
            }
            PMIX_RELEASE(output);
        }
    }
}

void pmix_iof_write_handler(int sd, short args, void *cbdata)
{
    pmix_iof_sink_t *sink = (pmix_iof_sink_t *) cbdata;
    pmix_iof_write_event_t *wev = &sink->wev;
    pmix_list_item_t *item;
    pmix_iof_write_output_t *output;
    int num_written, total_written = 0;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(sink);

    pmix_output_verbose(1, pmix_client_globals.iof_output,
                         "%s write:handler writing data to %d",
                         PMIX_NAME_PRINT(&pmix_globals.myid), wev->fd);

    while (NULL != (item = pmix_list_remove_first(&wev->outputs))) {
        output = (pmix_iof_write_output_t *) item;
        if (0 == output->numbytes) {
            /* the source that fed this marker has closed its stream */
            PMIX_RELEASE(output);
            if (2 < wev->fd) {
                /* a sink of our own making, fed by exactly that one
                 * source, every channel of which has now ended - see
                 * write_output_line: close the channel and stop. "pending" is
                 * deliberately left set so nothing re-arms the event on a
                 * descriptor that is gone */
                close(wev->fd);
                wev->fd = -1;
                return;
            }
            /* a shared stdout/stderr channel is fed by every source we
             * output for, so one of them closing must not stop it. Skip
             * the marker and keep draining: returning here would leave
             * "pending" set with the event un-armed, and since
             * write_output_line only activates the event when "pending"
             * is clear, every later chunk from every other source would
             * sit in this list unwritten until finalize */
            continue;
        }
        num_written = iof_write(wev->fd, output->data, output->numbytes);
        if (0 > num_written) {
            if (EAGAIN == errno || EINTR == errno) {
                /* push this item back on the front of the list */
                pmix_list_prepend(&wev->outputs, item);
                /* if the list is getting too large, abort */
                if (pmix_globals.output_limit < pmix_list_get_size(&wev->outputs)) {
                    pmix_output(0, "IO Forwarding is running too far behind - something is "
                                   "blocking us from writing");
                    goto ABORT;
                }
                /* leave the write event running so it will call us again
                 * when the fd is ready.
                 */
                wev->numtries++;
                if (PMIX_IOF_MAX_RETRIES < wev->numtries) {
                    /* give up */
                    pmix_output(0, "IO Forwarding is unable to output - something is "
                                "blocking us from writing");
                    goto ABORT;
                }
                goto NEXT_CALL;
            }
            /* otherwise, something bad happened so all we can do is abort
             * this attempt
             */
            PMIX_RELEASE(output);
            goto ABORT;
        } else if (output->numbytes > num_written) {
            /* incomplete write - adjust data to avoid duplicate output */
            memmove(output->data, &output->data[num_written], output->numbytes - num_written);
            /* adjust the number of bytes remaining to be written */
            output->numbytes -= num_written;
            /* push this item back on the front of the list */
            pmix_list_prepend(&wev->outputs, item);
            /* if the list is getting too large, abort */
            if (pmix_globals.output_limit < pmix_list_get_size(&wev->outputs)) {
                pmix_output(0, "IO Forwarding is running too far behind - something is blocking us "
                               "from writing");
                goto ABORT;
            }
            /* leave the write event running so it will call us again
             * when the fd is ready
             */
            wev->numtries = 0;
            goto NEXT_CALL;
        }
        PMIX_RELEASE(output);
        wev->numtries = 0;

        total_written += num_written;
        if (wev->always_writable && (PMIX_IOF_SINK_BLOCKSIZE <= total_written)) {
            /* If this is a regular file it will never tell us it will block
             * Write no more than PMIX_IOF_SINK_BLOCKSIZE at a time to allow
             * other fds to progress
             */
            goto NEXT_CALL;
        }
    }
ABORT:
    wev->pending = false;
    PMIX_POST_OBJECT(wev);
    return;
NEXT_CALL:
    PMIX_IOF_SINK_ACTIVATE(wev);
}

/* return true if we should read stdin from fd, false otherwise */
bool pmix_iof_stdin_check(int fd)
{
#if defined(HAVE_TCGETPGRP)
    if (isatty(fd) && (getpgrp() != tcgetpgrp(fd))) {
        return false;
    }
#endif
    return true;
}

/* Re-check whether our terminal has come back to us.
 *
 * PMIx is a library, and the signal dispositions of a process belong to
 * whoever wrote its main() - so we do not trap signals to learn this,
 * even though SIGCONT is what a shell sends. Two things go wrong when a
 * library does:
 *
 *  - it silently takes a signal away from its host. Libevent keeps ONE
 *    process-wide record of which event base owns signals (evsig_base in
 *    its signal.c), re-claimed both by adding a signal event and by
 *    entering event_base_loop, and the OS handler writes the signal
 *    number into whichever base holds it at that instant. A base with no
 *    event for that signal drops it. So our SIGCONT event on our own
 *    progress-thread base did not merely draw libevent's "Only one can
 *    have signals at a time" warning - it swallowed the host's signals
 *    too, and did so only when stdin was a terminal, which is what made
 *    it so hard to see. In PRRTE the casualty was SIGCHLD: "prterun -n 1
 *    head -1" typed at a terminal never returned, because the reap
 *    notice for the application went to us and we had no use for it
 *    (prrte issue #2709).
 *  - and a host that does not use libevent at all, or installs its own
 *    handler, has its disposition for that signal replaced from under
 *    it by a library it merely linked.
 *
 * Two rules keep the poll from costing a host anything it would notice,
 * and they are the price of doing this at all: the timer exists only
 * when a host has asked us to forward its stdin - pmix_iof_setup_stdin_read
 * is the sole thing that can arm it - and only while that stdin is
 * suspended for being in the background. A run that forwards no stdin, or
 * that has its terminal, never sets a timer; and the delay backs off, so
 * a process left in the background does not hold a fixed wakeup rate. An
 * XOFF suspension is deliberately not polled either: that one ends with
 * an XON that calls us back.
 *
 * Polling gives up nothing that matters. The terminal buffers what is
 * typed while we are not reading, so the interval bounds latency, not
 * data. It is also strictly more reliable than the signal was: nothing
 * guarantees a SIGCONT accompanies every change of the terminal's
 * foreground process group, whereas tcgetpgrp() answers the actual
 * question every time. */
static void stdin_resume_cb(int sd, short args, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(sd, args, cbdata);

    stdin_resume_active = false;
    pmix_iof_stdin_cb(0, 0, NULL);
}

static void stdin_resume_arm(void)
{
    struct timeval tv;

    if (stdin_resume_active) {
        return;
    }
    /* Back off the longer we go without the terminal. An "fg" a moment
     * after backgrounding is answered in iof_stdin_resume_interval, while
     * a process left in the background all day settles to one wakeup
     * every iof_stdin_resume_max_interval rather than holding a fixed
     * rate forever. stdin_resume_cancel() puts it back to the floor. */
    if (0 == stdin_resume_delay) {
        stdin_resume_delay = pmix_globals.iof_stdin_resume_interval;
    } else if (stdin_resume_delay < pmix_globals.iof_stdin_resume_max_interval) {
        stdin_resume_delay *= 2;
        if (stdin_resume_delay > pmix_globals.iof_stdin_resume_max_interval) {
            stdin_resume_delay = pmix_globals.iof_stdin_resume_max_interval;
        }
    }
    tv.tv_sec = stdin_resume_delay / 1000;
    tv.tv_usec = (stdin_resume_delay % 1000) * 1000;
    pmix_event_evtimer_set(pmix_globals.evbase, &stdin_resume_ev,
                           stdin_resume_cb, NULL);
    if (0 == pmix_event_evtimer_add(&stdin_resume_ev, &tv)) {
        stdin_resume_active = true;
    }
}

static void stdin_resume_cancel(void)
{
    if (stdin_resume_active) {
        pmix_event_del(&stdin_resume_ev);
        stdin_resume_active = false;
    }
    stdin_resume_delay = 0;
}

void pmix_iof_stdin_cb(int sd, short args, void *cbdata)
{
    bool backgrounded;
    pmix_iof_read_event_t *stdinev = (pmix_iof_read_event_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    /* the foreground poll passes no cbdata at all - it just means
     * "reconsider the stdin we know about", so resolve it to the one
     * read event there can be */
    if (NULL == stdinev) {
        stdinev = stdinev_global;
        if (NULL == stdinev) {
            return;
        }
    }

    PMIX_ACQUIRE_OBJECT(stdinev);

    /* ask about the descriptor this event actually reads, not about fd 0.
     * pmix_iof_setup_stdin_read() takes the descriptor as a parameter and
     * goes to the trouble of not setting O_NONBLOCK on fd 0, so a caller
     * is entitled to forward something else - and then the foreground
     * test below was answering for the wrong terminal. The fallback
     * mirrors the read handler's */
    backgrounded = !pmix_iof_stdin_check((0 > stdinev->fd) ? fileno(stdin)
                                                           : stdinev->fd);

    /* a suspended stream stays suspended until an XON says otherwise -
     * having our terminal back does not override the fact that the far
     * end cannot take the data */
    if (!stdinev->xoff && !backgrounded) {
        stdin_resume_cancel();
        PMIX_IOF_READ_ACTIVATE(stdinev);
        return;
    }

    pmix_event_del(&stdinev->ev);
    stdinev->active = false;
    PMIX_POST_OBJECT(stdinev);

    /* An XOFF ends with an XON that calls us back, but nobody sends us
     * anything when the terminal changes hands - so that is the one
     * suspension we have to keep looking at. */
    if (backgrounded) {
        stdin_resume_arm();
    }
}

/* PMIx_Notify_event with a NULL cbfunc is its BLOCKING form: it posts a
 * caddy to the progress thread and then PMIX_WAIT_THREADs on it. The
 * callback below already runs on that thread, so waiting there is
 * waiting for ourselves - the caddy can never fire, and the progress
 * thread is dead for the life of the process. Handing it a do-nothing
 * completion takes the non-blocking path instead, which is what every
 * other in-library notifier does (see pmix_pfexec.c, psensor/file). */
static void iof_ntfy_cbfunc(pmix_status_t status, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(status, cbdata);
}

static void iof_stdin_cbfunc(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                             pmix_buffer_t *buf, void *cbdata)
{
    pmix_iof_read_event_t *stdinev = (pmix_iof_read_event_t *) cbdata;
    int cnt;
    pmix_status_t rc, ret;
    PMIX_HIDE_UNUSED_PARAMS(hdr);

    PMIX_ACQUIRE_OBJECT(stdinev);

    /* check the return status */
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ret, &cnt, PMIX_STATUS);
    if (PMIX_SUCCESS != rc) {
        pmix_event_del(&stdinev->ev);
        stdinev->active = false;
        PMIX_POST_OBJECT(stdinev);
        return;
    }
    /* the far end is backed up: suspend the stream, but leave it intact.
     * This is not a failure - no data was lost and the stream will be
     * resumed by an XON, so the tool is not told anything is wrong */
    if (PMIX_ERR_IOF_XOFF == ret) {
        stdinev->xoff = true;
        pmix_event_del(&stdinev->ev);
        stdinev->active = false;
        PMIX_POST_OBJECT(stdinev);
        pmix_output_verbose(1, pmix_client_globals.iof_output,
                            "%s iof:stdin suspended by server",
                            PMIX_NAME_PRINT(&pmix_globals.myid));
        return;
    }

    /* if the status wasn't success, then terminate the forward */
    if (PMIX_SUCCESS != ret) {
        pmix_event_del(&stdinev->ev);
        stdinev->active = false;
        PMIX_POST_OBJECT(stdinev);
        if (PMIX_ERR_IOF_COMPLETE != ret) {
            /* generate an IOF-failed event so the tool knows */
            PMIx_Notify_event(PMIX_ERR_IOF_FAILURE, &pmix_globals.myid, PMIX_RANGE_PROC_LOCAL, NULL,
                              0, iof_ntfy_cbfunc, NULL);
        }
        return;
    }

    /* an XOFF may have arrived on its own while this chunk was in flight */
    if (stdinev->xoff) {
        return;
    }

    pmix_iof_stdin_cb(0, 0, stdinev);
}

/* carries the pushed data and the read event that produced it into the
 * host's completion callback, so the completion can both free the data
 * and decide whether to ask for the next chunk */
typedef struct {
    pmix_byte_object_t *bo;
    pmix_iof_read_event_t *rev;
} pmix_iof_push_caddy_t;

/* completion of a host push_stdin: the read is deliberately NOT re-armed
 * until we get here, so the host's pace is the stdin producer's pace and
 * a refusal has something to act on. PMIX_ERR_IOF_XOFF means the host
 * took the data and wants the stream suspended - leave the event
 * un-armed, and an XON through PMIx_server_IOF_flow_control will restart
 * it. Any other status is advisory: we have no way to re-deliver the
 * chunk, so keep reading rather than silently stranding the stream. */
static void opcbfn(pmix_status_t status, void *cbdata)
{
    pmix_iof_push_caddy_t *cd = (pmix_iof_push_caddy_t *) cbdata;
    pmix_iof_read_event_t *rev;

    PMIX_ACQUIRE_OBJECT(cd);

    rev = cd->rev;
    PMIX_BYTE_OBJECT_FREE(cd->bo, 1);
    free(cd);

    if (NULL == rev) {
        return;
    }
    if (PMIX_ERR_IOF_XOFF == status) {
        rev->xoff = true;
        pmix_output_verbose(1, pmix_client_globals.iof_output,
                            "%s iof:push_stdin suspended by host",
                            PMIX_NAME_PRINT(&pmix_globals.myid));
        return;
    }
    if (rev->xoff) {
        /* an XOFF arrived while this push was in flight */
        return;
    }
    pmix_iof_stdin_cb(0, 0, rev);
}

/* relay a flow-control request to one peer that has pushed stdin to us */
static void relay_flow_control(pmix_peer_t *peer, const pmix_proc_t *source,
                               pmix_iof_channel_t channel, bool xoff,
                               const pmix_info_t directives[], size_t ndirs)
{
    pmix_buffer_t *msg;
    pmix_status_t rc;
    pmix_proc_t src;

    /* a peer that predates flow control has no recv posted on this tag,
     * and an unmatched message is an error at the far end - so say
     * nothing to it. It simply keeps sending, which is what it did
     * before this existed */
    if (PMIX_PEER_IS_EARLIER(peer, 7, 0, 0)) {
        return;
    }

    msg = PMIX_NEW(pmix_buffer_t);
    if (NULL == msg) {
        return;
    }
    /* a NULL source goes on the wire as a wildcard so the far end,
     * which may relay onward again, reads the same request we did */
    if (NULL == source) {
        PMIX_LOAD_PROCID(&src, NULL, PMIX_RANK_WILDCARD);
    } else {
        memcpy(&src, source, sizeof(pmix_proc_t));
    }
    PMIX_BFROPS_PACK(rc, peer, msg, &src, 1, PMIX_PROC);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    PMIX_BFROPS_PACK(rc, peer, msg, &channel, 1, PMIX_IOF_CHANNEL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    PMIX_BFROPS_PACK(rc, peer, msg, &xoff, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    PMIX_BFROPS_PACK(rc, peer, msg, &ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    if (0 < ndirs) {
        PMIX_BFROPS_PACK(rc, peer, msg, (pmix_info_t*)directives, ndirs, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return;
        }
    }

    PMIX_PTL_SEND_ONEWAY(rc, peer, msg, PMIX_PTL_TAG_IOF_CONTROL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
    }
}

pmix_status_t pmix_iof_flow_control(const pmix_proc_t *source,
                                    pmix_iof_channel_t channel,
                                    bool xoff,
                                    const pmix_info_t directives[], size_t ndirs)
{
    pmix_peer_t *peer;
    int i;

    /* stdin is the only stream anyone can be told to stop producing -
     * output flows the other way, and its producer is a process we do
     * not control */
    if (!(PMIX_FWD_STDIN_CHANNEL & channel)) {
        return PMIX_ERR_NOT_SUPPORTED;
    }

    pmix_output_verbose(1, pmix_client_globals.iof_output,
                        "%s iof: flow control %s for %s",
                        PMIX_NAME_PRINT(&pmix_globals.myid),
                        xoff ? "XOFF" : "XON",
                        (NULL == source) ? "ALL" : PMIX_NAME_PRINT(source));

    /* first, any stdin we are reading on our own behalf - we are its
     * producer, so our own identity is what a source names. A NULL
     * source means everyone; otherwise PMIx_Check_procid honors a
     * wildcard nspace and/or rank */
    if (NULL != stdinev_global &&
        (NULL == source || PMIx_Check_procid(source, &pmix_globals.myid))) {
        if (xoff) {
            stdinev_global->xoff = true;
            if (stdinev_global->active) {
                pmix_event_del(&stdinev_global->ev);
                stdinev_global->active = false;
                PMIX_POST_OBJECT(stdinev_global);
            }
        } else if (stdinev_global->xoff) {
            stdinev_global->xoff = false;
            /* route the restart through the usual check so a backgrounded
             * tty is still not read from */
            pmix_iof_stdin_cb(0, 0, stdinev_global);
        }
    }

    /* now anyone who has been pushing stdin to us. A launcher does both
     * halves, which is what carries the request back down a chain of
     * them to whoever actually holds the input stream */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        for (i = 0; i < pmix_server_globals.clients.size; i++) {
            peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, i);
            if (NULL == peer || peer->finalized || !peer->stdin_producer) {
                continue;
            }
            if (NULL == peer->info) {
                continue;
            }
            if (NULL != source && !PMIX_CHECK_NAMES(source, &peer->info->pname)) {
                continue;
            }
            relay_flow_control(peer, source, channel, xoff, directives, ndirs);
        }
    }

    return PMIX_SUCCESS;
}

bool pmix_iof_sender_is_upstream(struct pmix_peer_t *pr)
{
    pmix_peer_t *peer = (pmix_peer_t *) pr;

    if (NULL == peer) {
        return false;
    }
    if (peer == pmix_globals.mypeer || peer->upstream) {
        return true;
    }
    pmix_output_verbose(2, pmix_client_globals.iof_output,
                        "%s ignoring a server's message from a peer we did not connect to",
                        PMIX_NAME_PRINT(&pmix_globals.myid));
    return false;
}

/* recv callback for PMIX_PTL_TAG_IOF_CONTROL - our server telling us to
 * suspend or resume the stdin we are feeding it */
void pmix_iof_flow_control_handler(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                                   pmix_buffer_t *buf, void *cbdata)
{
    pmix_proc_t source;
    pmix_iof_channel_t channel;
    bool xoff;
    size_t ndirs = 0;
    pmix_info_t *directives = NULL;
    int32_t cnt;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(hdr, cbdata);

    if (!pmix_iof_sender_is_upstream(peer)) {
        return;
    }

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
    PMIX_BFROPS_UNPACK(rc, peer, buf, &xoff, &cnt, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    cnt = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ndirs, &cnt, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }
    if (!pmix_bfrop_count_fits(buf, ndirs, PMIX_INFO)) {
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return;
    }
    if (0 < ndirs) {
        PMIX_INFO_CREATE(directives, ndirs);
        if (NULL == directives) {
            return;
        }
        cnt = ndirs;
        PMIX_BFROPS_UNPACK(rc, peer, buf, directives, &cnt, PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_INFO_FREE(directives, ndirs);
            return;
        }
    }

    /* "everyone" travels as a wildcard rather than as an absent source,
     * and a wildcard nspace/rank already matches every producer */
    rc = pmix_iof_flow_control(&source, channel, xoff, directives, ndirs);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    if (NULL != directives) {
        PMIX_INFO_FREE(directives, ndirs);
    }
}

/* this is the read handler for stdin */
void pmix_iof_read_local_handler(int sd, short args, void *cbdata)
{
    pmix_iof_read_event_t *rev = (pmix_iof_read_event_t *) cbdata;
    unsigned char data[PMIX_IOF_BASE_MSG_MAX];
    int32_t numbytes;
    pmix_status_t rc;
    pmix_buffer_t *msg;
    pmix_cmd_t cmd = PMIX_IOF_PUSH_CMD;
    pmix_byte_object_t bo, *boptr;
    pmix_iof_push_caddy_t *cd;
    int fd;
    pmix_pfexec_child_t *child = (pmix_pfexec_child_t *) rev->childproc;
    pmix_pfexec_child_t *tgt;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    PMIX_ACQUIRE_OBJECT(rev);

    if (0 > rev->fd) {
        fd = fileno(stdin);
    } else {
        fd = rev->fd;
    }
    /* read up to the fragment size */
    memset(data, 0, PMIX_IOF_BASE_MSG_MAX);
    numbytes = read(fd, data, sizeof(data));

    /* The event has fired, so it's no longer active until we
     re-add it */
    rev->active = false;

    if (0 > numbytes) {
        /* either we have a connection error or it was a non-blocking read */

        /* non-blocking, retry */
        if (EAGAIN == errno || EINTR == errno) {
            PMIX_IOF_READ_ACTIVATE(rev);
            return;
        }

        pmix_output_verbose(1, pmix_client_globals.iof_output,
                             "%s iof:read handler Error on %s",
                             PMIX_NAME_PRINT(&pmix_globals.myid),
                             PMIx_IOF_channel_string(rev->channel));
        /* Un-recoverable error */
        bo.bytes = NULL;
        bo.size = 0;
        numbytes = 0;
    } else {
        bo.bytes = (char *) data;
        bo.size = numbytes;
    }

    /* if this is stdout or stderr of a child, then just output it */
    if (NULL != child &&
        (PMIX_FWD_STDOUT_CHANNEL == rev->channel ||
         PMIX_FWD_STDERR_CHANNEL == rev->channel)) {
        /* A spawn may have turned this channel off, which PMIx_Spawn(3)
         * documents as a request for silence and not merely for "no
         * subscription": a connected launcher honors it by registering
         * nothing for the channel, so the bytes are read on the node and
         * go nowhere. Do the same for a job we fork/exec'd ourselves.
         * The pipe is still drained - a channel nobody wants must not be
         * left to fill and stall the child - and the EOF bookkeeping
         * below still runs, since that is how we learn the child died. */
        if (rev->channel & child->channels) {
            rc = pmix_iof_write_output(&rev->name, rev->channel, &bo);
        } else {
            /* it still goes to the files the job named, if any */
            rc = pmix_iof_write_output_files(&rev->name, rev->channel, &bo);
        }
        if (0 > rc) {
            PMIX_ERROR_LOG(rc);
        }
        /* if the number of bytes is zero, then we just delete the event - there
         * is no need to pass it upstream as WE are the ones holding the event
         * and associated file descriptor */
        if (0 == numbytes) {
            if (NULL != child &&
                (NULL == child->stdoutev || !child->stdoutev->active) &&
                (NULL == child->stderrev || !child->stderrev->active)) {
                if (child->completed) {
                    PMIX_PFEXEC_CHK_COMPLETE(child);
                } else {
                    /* the last pipe just closed, which for a child that
                     * forwards its output is normally the moment it died.
                     * pfexec polls for exit status rather than trapping
                     * SIGCHLD, so ask now instead of waiting for its timer
                     * - it will complete the child itself if it reaps one. */
                    pmix_pfexec_reap_check();
                }
            }
            return;
        }
        goto reactivate;
    }

    /* if it is stdin that was read, then see if we have a sink
     * for a child of ours that matches this target - this has precedence over
     * anything else */
    if (PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer)) {
        if (rev == stdinev_global && NULL != rev->targets) {
            /* a separate variable: "child" is this read event's own
             * child, and the code above still means it */
            PMIX_LIST_FOREACH(tgt, &pmix_pfexec_globals.children, pmix_pfexec_child_t) {
                if (PMIX_CHECK_PROCID(&tgt->proc, &rev->targets[0])) {
                    /* send the input to that target */
                    rc = write_output_line(&tgt->proc, &tgt->stdinsink.wev, NULL,
                                           PMIX_FWD_STDIN_CHANNEL, false, false, &bo);
                    if (PMIX_SUCCESS != rc) {
                        PMIX_ERROR_LOG(rc);
                    }
                    goto reactivate;
                }
            }
        }
    }

    /* if I am a launcher or a tool and connected to a server, then
     * we want to send things to our server for relay */
    if ((PMIX_PEER_IS_LAUNCHER(pmix_globals.mypeer) ||
         PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) &&
        pmix_atomic_check_bool(&pmix_globals.connected)) {
        goto forward;
    }

    /* if I am a server, then push this up to my host */
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer)) {
        if (NULL == pmix_host_server.push_stdin) {
            /* nothing we can do with this info - no point in reactivating it */
            return;
        }
        PMIX_BYTE_OBJECT_CREATE(boptr, 1);
        if (NULL == boptr) {
            PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
            return;
        }
        if (0 < bo.size) {
            boptr->bytes = (char*)malloc(bo.size);
            if (NULL == boptr->bytes) {
                PMIX_ERROR_LOG(PMIX_ERR_NOMEM);
                PMIX_BYTE_OBJECT_FREE(boptr, 1);
                return;
            }
            memcpy(boptr->bytes, bo.bytes, bo.size);
            boptr->size = bo.size;
        }
        cd = (pmix_iof_push_caddy_t*)malloc(sizeof(pmix_iof_push_caddy_t));
        if (NULL == cd) {
            PMIX_BYTE_OBJECT_FREE(boptr, 1);
            return;
        }
        cd->bo = boptr;
        /* a zero-byte push is the last one this stream will ever make, so
         * there is nothing for the completion to re-arm */
        cd->rev = (0 == bo.size) ? NULL : rev;
        /* push this to the host even when it is empty - a zero-byte push is
         * how the host learns that our stdin has closed so it can close the
         * targets' stdin in turn. Dropping it leaves every target waiting on
         * an EOF that never arrives
         */
        PMIX_HOST_UPCALL(rc, op, push_stdin, opcbfn, cd, &pmix_globals.myid, rev->targets,
                         rev->ntargets, rev->directives, rev->ndirs, boptr);
        if (0 == bo.size) {
            /* our stdin fd has closed - there is nothing left to read, so
             * do not reactivate the event
             */
            if (PMIX_SUCCESS != rc) {
                /* the host will not call back - dispose of the caddy ourselves */
                opcbfn(rc, cd);
            }
            return;
        }
        if (PMIX_SUCCESS != rc) {
            /* by the host up-call convention a non-success return means the
             * host will not call our completion, so it is ours to run - and
             * it is what decides whether we read the next chunk. Note that
             * PMIX_ERR_IOF_XOFF arrives here too, and suspends us. */
            opcbfn(rc, cd);
        }
        /* the completion re-arms the read - do NOT do it here, or the host
         * has no way to pace us */
        return;
    }

forward:
    /* pass the data to our PMIx server so it can relay it
     * to the host RM for distribution */
    msg = PMIX_NEW(pmix_buffer_t);
    if (NULL == msg) {
        /* don't restart the event - just return */
        return;
    }
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &cmd, 1, PMIX_COMMAND);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    /* pack the number of targets */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &rev->ntargets, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    /* and the targets */
    if (0 < rev->ntargets) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, rev->targets, rev->ntargets,
                         PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return;
        }
    }
    /* pack the number of directives */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &rev->ndirs, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }
    /* and the directives */
    if (0 < rev->ndirs) {
        PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, rev->directives, rev->ndirs,
                         PMIX_INFO);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
            PMIX_RELEASE(msg);
            return;
        }
    }

    /* pack the data */
    PMIX_BFROPS_PACK(rc, pmix_client_globals.myserver, msg, &bo, 1, PMIX_BYTE_OBJECT);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        return;
    }

    /* send it to the server. On success the read is re-armed by
     * iof_stdin_cbfunc when the server acknowledges this chunk, not
     * here - that ack is what lets the far end pace us, and re-arming
     * now would both defeat it and leave the event armed twice */
    PMIX_PTL_SEND_RECV(rc, pmix_client_globals.myserver, msg, iof_stdin_cbfunc, rev);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        PMIX_RELEASE(msg);
        /* no ack is coming, so re-arm here or the stream stalls */
        goto reactivate;
    }
    return;

reactivate:
    if (0 < numbytes && !rev->xoff) {
        PMIX_IOF_READ_ACTIVATE(rev);
    }

    /* nothing more to do */
    return;
}

/* class instances */
static void iof_sink_construct(pmix_iof_sink_t *ptr)
{
    PMIX_LOAD_PROCID(&ptr->name, NULL, PMIX_RANK_UNDEF);
    ptr->tag = PMIX_FWD_NO_CHANNELS;
    PMIX_CONSTRUCT(&ptr->wev, pmix_iof_write_event_t);
    ptr->xoff = false;
    ptr->exclusive = false;
    ptr->closed = false;
    ptr->unopened = false;
}
static void iof_sink_destruct(pmix_iof_sink_t *ptr)
{
    // flush any residuals on this namespace's sinks, and dump their output
    if (PMIX_PEER_IS_SERVER(pmix_globals.mypeer) || PMIX_PEER_IS_TOOL(pmix_globals.mypeer)) {
        flush_sink_residuals(ptr);
    }
    pmix_iof_static_dump_output(ptr);

    // close the sink
    if (0 <= ptr->wev.fd) {
        pmix_output_verbose(20, pmix_client_globals.iof_output,
                            "%s iof: closing sink for process %s on fd %d",
                            PMIX_NAME_PRINT(&pmix_globals.myid),
                            PMIX_NAME_PRINT(&ptr->name), ptr->wev.fd);
    }
    /* Always tear down the write event: the write handler sets wev.fd to
     * -1 after writing an EOF buffer, so gating the destruct on a valid
     * fd would leave the event armed in libevent and leak the queued
     * outputs list. The wev destructor guards its own close() against an
     * invalid fd. */
    PMIX_DESTRUCT(&ptr->wev);
}
PMIX_CLASS_INSTANCE(pmix_iof_sink_t,
                    pmix_list_item_t,
                    iof_sink_construct,
                    iof_sink_destruct);

static void iof_read_event_construct(pmix_iof_read_event_t *rev)
{
    rev->tv.tv_sec = 0;
    rev->tv.tv_usec = 0;
    rev->fd = -1;
    PMIX_LOAD_PROCID(&rev->name, NULL, PMIX_RANK_UNDEF);
    rev->channel = PMIX_FWD_NO_CHANNELS;
    rev->active = false;
    rev->childproc = NULL;
    rev->always_readable = false;
    rev->targets = NULL;
    rev->ntargets = 0;
    rev->directives = NULL;
    rev->ndirs = 0;
    rev->xoff = false;
}
static void iof_read_event_destruct(pmix_iof_read_event_t *rev)
{
    if (rev->active) {
        pmix_event_del(&rev->ev);
    }
    /* Only close a descriptor we opened. The read events this library
     * builds are either on a pipe it created (pfexec's children) or on
     * fileno(stdin), which belongs to the application - taking the
     * caller's stdin away when the library shuts down is not ours to do.
     * The write-event destructor guards itself the same way. */
    if (2 < rev->fd) {
        pmix_output_verbose(20, pmix_client_globals.iof_output, "%s iof: closing fd %d",
                             PMIX_NAME_PRINT(&pmix_globals.myid), rev->fd);
        close(rev->fd);
        rev->fd = -1;
    }
    if (NULL != rev->targets) {
        PMIX_PROC_FREE(rev->targets, rev->ntargets);
    }
    if (NULL != rev->directives) {
        PMIX_INFO_FREE(rev->directives, rev->ndirs);
    }
}
PMIX_CLASS_INSTANCE(pmix_iof_read_event_t, pmix_object_t, iof_read_event_construct,
                    iof_read_event_destruct);

static void iof_write_event_construct(pmix_iof_write_event_t *wev)
{
    wev->pending = false;
    wev->always_writable = false;
    wev->numtries = 0;
    /* "ev" is left as the object zeroing gave it: PMIX_IOF_SINK_DEFINE
     * arms it once a descriptor is known, and "evset" says whether that
     * has happened. Nothing to allocate - see the note on the member. */
    wev->evset = false;
    wev->fd = -1;
    PMIX_CONSTRUCT(&wev->outputs, pmix_list_t);
    wev->tv.tv_sec = 0;
    wev->tv.tv_usec = 0;
    wev->file = NULL;
    wev->dropped = false;
    wev->carries = PMIX_FWD_NO_CHANNELS;
    wev->ended = PMIX_FWD_NO_CHANNELS;
}
static void iof_write_event_destruct(pmix_iof_write_event_t *wev)
{
    if (wev->pending) {
        pmix_event_del(&wev->ev);
    }
    if (2 < wev->fd) {
        pmix_output_verbose(20, pmix_client_globals.iof_output,
                             "%s iof: closing fd %d for write event",
                             PMIX_NAME_PRINT(&pmix_globals.myid), wev->fd);
        close(wev->fd);
    }
    if (NULL != wev->file) {
        /* what it has been given is still written */
        pmix_iof_writer_close(wev->file);
        wev->file = NULL;
    }
    PMIX_LIST_DESTRUCT(&wev->outputs);
}
PMIX_CLASS_INSTANCE(pmix_iof_write_event_t, pmix_list_item_t, iof_write_event_construct,
                    iof_write_event_destruct);

static void wocon(pmix_iof_write_output_t *p)
{
    p->data = NULL;
    p->numbytes = 0;
}
static void wodes(pmix_iof_write_output_t *p)
{
    if (NULL != p->data) {
        free(p->data);
    }
}
PMIX_CLASS_INSTANCE(pmix_iof_write_output_t,
                    pmix_list_item_t,
                    wocon, wodes);

static void iofrescon(pmix_iof_residual_t *p)
{
    PMIX_LOAD_PROCID(&p->name, NULL, PMIX_RANK_UNDEF);
    p->channel = NULL;
    /* every field of the flags is overwritten wholesale when the
     * residual is filled in - see pmix_iof_write_output */
    memset(&p->flags, 0, sizeof(p->flags));
    p->stream = PMIX_FWD_NO_CHANNELS;
    p->copystdout = false;
    p->copystderr = false;
    PMIX_BYTE_OBJECT_CONSTRUCT(&p->bo);
}
static void iofresdes(pmix_iof_residual_t *p)
{
    if (NULL != p->bo.bytes) {
        free(p->bo.bytes);
    }
}
PMIX_CLASS_INSTANCE(pmix_iof_residual_t,
                    pmix_list_item_t,
                    iofrescon, iofresdes);

static void iofpendcon(pmix_iof_pending_t *p)
{
    PMIX_LOAD_PROCID(&p->name, NULL, PMIX_RANK_UNDEF);
    p->stream = PMIX_FWD_NO_CHANNELS;
    PMIX_BYTE_OBJECT_CONSTRUCT(&p->bo);
}
static void iofpenddes(pmix_iof_pending_t *p)
{
    if (NULL != p->bo.bytes) {
        free(p->bo.bytes);
    }
}
PMIX_CLASS_INSTANCE(pmix_iof_pending_t,
                    pmix_list_item_t,
                    iofpendcon, iofpenddes);
