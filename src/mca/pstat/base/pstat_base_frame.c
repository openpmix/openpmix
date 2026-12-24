/*
 * Copyright (c) 2004-2005 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2008-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2014-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2019      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "pmix_config.h"

#include "pmix_common.h"
#include "src/include/pmix_globals.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/mca.h"
#include "src/common/pmix_user_worker.h"
#include "src/include/pmix_globals.h"
#include "src/mca/base/pmix_mca_base_component_repository.h"
#include "src/mca/pstat/base/base.h"
#include "src/mca/pstat/pstat.h"
#include "src/util/pmix_output.h"

/*
 * The following file was created by configure.  It contains extern
 * statements and the definition of an array of pointers to each
 * component's public pmix_mca_base_component_t struct.
 */
#include "src/mca/pstat/base/static-components.h"

/* unsupported functions */
static pmix_status_t pmix_pstat_base_unsupported_init(void);
static pmix_status_t pmix_pstat_base_unsupported_query(pmix_proc_t *requestor,
                                                       const pmix_info_t *monitor, pmix_status_t error,
                                                       const pmix_info_t directives[], size_t ndirs,
                                                       pmix_pstat_base_cbfunc_t cbfunc, void *cbdata);
static pmix_status_t pmix_pstat_base_unsupported_finalize(void);

/*
 * Globals
 */
pmix_pstat_base_component_t *pmix_pstat_base_component = NULL;
pmix_pstat_base_module_t pmix_pstat = {
    pmix_pstat_base_unsupported_init,
    pmix_pstat_base_unsupported_query,
    pmix_pstat_base_unsupported_finalize
};
pmix_pstat_base_t pmix_pstat_base = {
    .evbase = NULL,
    .ops = PMIX_LIST_STATIC_INIT(pmix_pstat_base.ops),
    .max_per_peer = 16,
    .users = PMIX_LIST_STATIC_INIT(pmix_pstat_base.users),
    .max_procs = PMIX_COUNT_LIMIT
};

static bool use_separate_thread = false;

static int pmix_pstat_register(pmix_mca_base_register_flag_t flags)
{
    (void) flags;
    (void) pmix_mca_base_var_register("pmix", "pstat", "base", "use_separate_thread",
                                      "Has no effect: resource usage is always sampled on "
                                      "threads other than the library's own",
                                      PMIX_MCA_BASE_VAR_TYPE_BOOL,
                                      &use_separate_thread);
    (void) pmix_mca_base_var_register("pmix", "pstat", "base", "max_monitors_per_peer",
                                      "Most periodic resource monitors one process may hold "
                                      "at once; each is sampled on a timer by the server "
                                      "(default: 16)",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &pmix_pstat_base.max_per_peer);
    return PMIX_SUCCESS;
}

static int pmix_pstat_base_close(void)
{
    /* The progress thread has stopped, so no timer fires and no sample
     * completes. One that pmix_user_worker_finalize() gave up on may still
     * be running: it has a reference to its op, and what it runs is code of
     * the component, so the component has to stay loaded */
    pmix_mca_base_component_repository_keep = pmix_user_worker_left();
    pmix_pstat_base_stop();
    PMIX_LIST_DESTRUCT(&pmix_pstat_base.ops);
    PMIX_LIST_DESTRUCT(&pmix_pstat_base.users);
    /* let the selected module finalize */
    if (NULL != pmix_pstat.finalize) {
        pmix_pstat.finalize();
    }
    pmix_pstat_base.evbase = NULL;

    /* Put the unsupported stubs back. The module we are holding belongs to
     * a component that components_close is about to let go of - and under
     * --enable-mca-dso that means its plugin is unloaded. A server that
     * finalizes and initializes again re-runs select, but select only
     * overwrites pmix_pstat when it finds a component; if the second cycle
     * finds none, every one of these pointers would still name the last
     * cycle's unloaded plugin instead of falling back to unsupported. */
    pmix_pstat.init = pmix_pstat_base_unsupported_init;
    pmix_pstat.query = pmix_pstat_base_unsupported_query;
    pmix_pstat.finalize = pmix_pstat_base_unsupported_finalize;
    pmix_pstat_base_component = NULL;

    return pmix_mca_base_framework_components_close(&pmix_pstat_base_framework, NULL);
}

static int pmix_pstat_base_open(pmix_mca_base_open_flag_t flags)
{
    int rc;

    /* the timers of repeating monitors; what they start is done on the
     * thread of the monitor's user */
    pmix_pstat_base.evbase = pmix_globals.evbase;
    PMIX_CONSTRUCT(&pmix_pstat_base.ops, pmix_list_t);
    PMIX_CONSTRUCT(&pmix_pstat_base.users, pmix_list_t);

    /* Open up all available components */
    rc = pmix_mca_base_framework_components_open(&pmix_pstat_base_framework, flags);
    if (PMIX_SUCCESS != rc) {
        /* When a framework's open fails, the base never sets the OPEN
         * flag, and so never calls the framework's close function */
        PMIX_LIST_DESTRUCT(&pmix_pstat_base.ops);
        PMIX_LIST_DESTRUCT(&pmix_pstat_base.users);
        pmix_pstat_base.evbase = NULL;
    }
    return rc;
}

PMIX_MCA_BASE_VERSIONED_FRAMEWORK_DECLARE(pmix, pstat, "process statistics",
                                pmix_pstat_register, pmix_pstat_base_open,
                                pmix_pstat_base_close, pmix_mca_pstat_base_static_components, 0);

static pmix_status_t pmix_pstat_base_unsupported_init(void)
{
    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t pmix_pstat_base_unsupported_query(pmix_proc_t *requestor,
                                                       const pmix_info_t *monitor, pmix_status_t error,
                                                       const pmix_info_t directives[], size_t ndirs,
                                                       pmix_pstat_base_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(requestor, monitor, error, directives, ndirs, cbfunc, cbdata);

    return PMIX_ERR_NOT_SUPPORTED;
}

static pmix_status_t pmix_pstat_base_unsupported_finalize(void)
{
    return PMIX_ERR_NOT_SUPPORTED;
}

static void opcon(pmix_pstat_op_t *p)
{
    /* every member a consumer might read is set here. requestor and
     * eventcode are the two that matter: a periodic op notifies with
     * PMIx_Notify_event(eventcode) scoped to requestor, so an op that
     * reached that point without them would raise a status nobody meant
     * at a process nobody named. Both real components assign them
     * immediately after PMIX_NEW, which is what keeps this latent rather
     * than live - but nothing enforces that. ev is the one member left
     * alone: libevent arms it, and it is only ever touched under the
     * active flag, which starts false. */
    p->ended = false;
    p->sampling = false;
    p->uid = (uid_t) -1;
    p->collect = NULL;
    p->readers = NULL;
    p->hostname = NULL;
    p->nodeid = UINT32_MAX;
    p->procs = false;
    p->node = false;
    PMIX_PROC_CONSTRUCT(&p->requestor);
    p->eventcode = PMIX_SUCCESS;
    p->id = NULL;
    /* overwritten by PMIX_PSTAT_OP_START before the timer is armed */
    p->tv.tv_sec = 0;
    p->tv.tv_usec = 0;
    p->active = false;
    p->rate = 0;
    PMIX_CONSTRUCT(&p->targets, pmix_list_t);
    memset(&p->disks, 0, sizeof(p->disks));
    memset(&p->nets, 0, sizeof(p->nets));
    PMIX_PROCSTATS_INIT(&p->pstats);
    PMIX_NDSTATS_INIT(&p->ndstats);
    PMIX_NETSTATS_INIT(&p->netstats);
    PMIX_DKSTATS_INIT(&p->dkstats);
}
void pmix_pstat_free_names(pmix_pstat_names_t *p)
{
    if (NULL != p->names) {
        PMIx_Argv_free(p->names);
    }
    if (NULL != p->seen) {
        PMIX_RELEASE(p->seen);
    }
    memset(p, 0, sizeof(*p));
}
static void opdes(pmix_pstat_op_t *p)
{
    if (p->active) {
        pmix_event_del(&p->ev);
    }
    if (NULL != p->id) {
        free(p->id);
    }
    free(p->hostname);
    PMIX_LIST_DESTRUCT(&p->targets);
    pmix_pstat_free_names(&p->disks);
    pmix_pstat_free_names(&p->nets);
}
PMIX_CLASS_INSTANCE(pmix_pstat_op_t,
                    pmix_list_item_t,
                    opcon, opdes);

static void tgtcon(pmix_pstat_target_t *p)
{
    p->named = false;
    PMIX_PROC_CONSTRUCT(&p->name);
    p->pid = 0;
    p->owner = (uid_t) -1;
}
PMIX_CLASS_INSTANCE(pmix_pstat_target_t,
                    pmix_list_item_t,
                    tgtcon, NULL);

static void smcon(pmix_pstat_sample_t *p)
{
    p->op = NULL;
    p->repeat = false;
    p->directives = NULL;
    p->ndirs = 0;
    p->cbfunc = NULL;
    p->cbdata = NULL;
    p->taken = false;
    p->status = PMIX_SUCCESS;
    p->results = NULL;
    p->nresults = 0;
}
static void smdes(pmix_pstat_sample_t *p)
{
    if (NULL != p->results) {
        PMIX_INFO_FREE(p->results, p->nresults);
    }
    if (NULL != p->op) {
        PMIX_RELEASE(p->op);
    }
}
PMIX_CLASS_INSTANCE(pmix_pstat_sample_t,
                    pmix_list_item_t,
                    smcon, smdes);

static void uscon(pmix_pstat_user_t *p)
{
    p->uid = (uid_t) -1;
    p->running = NULL;
    PMIX_CONSTRUCT(&p->waiting, pmix_list_t);
}
static void usdes(pmix_pstat_user_t *p)
{
    PMIX_LIST_DESTRUCT(&p->waiting);
}
PMIX_CLASS_INSTANCE(pmix_pstat_user_t,
                    pmix_list_item_t,
                    uscon, usdes);
