/*
 * Copyright (c) 2009      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2013      Los Alamos National Security, LLC.  All rights reserved.
 * Copyright (c) 2017-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2020      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021      Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/** @file:
 */

#ifndef PMIX_PSENSOR_BASE_H_
#define PMIX_PSENSOR_BASE_H_

#include "src/include/pmix_config.h"

#include "src/class/pmix_list.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/mca.h"

#include "src/mca/psensor/psensor.h"
#include "src/threads/pmix_mutex.h"

BEGIN_C_DECLS

/*
 * MCA Framework
 */
PMIX_EXPORT extern pmix_mca_base_framework_t pmix_psensor_base_framework;

PMIX_EXPORT int pmix_psensor_base_select(void);

/* define a struct to hold framework-global values */
typedef struct {
    pmix_list_t actives;
    pmix_event_base_t *evbase;
    bool selected;
    /* how many monitors each peer holds, across every component - see
     * pmix_psensor_base_claim() */
    pmix_mutex_t lock;
    pmix_list_t claims;
    int max_per_peer;
} pmix_psensor_base_t;

typedef struct {
    pmix_list_item_t super;
    pmix_psensor_base_component_t *component;
    pmix_psensor_base_module_t *module;
    int priority;
} pmix_psensor_active_module_t;
PMIX_EXPORT PMIX_CLASS_DECLARATION(pmix_psensor_active_module_t);

PMIX_EXPORT extern pmix_psensor_base_t pmix_psensor_base;

PMIX_EXPORT pmix_status_t pmix_psensor_base_start(pmix_peer_t *requestor, pmix_status_t error,
                                                  const pmix_info_t *monitor,
                                                  const pmix_info_t directives[], size_t ndirs);

PMIX_EXPORT pmix_status_t pmix_psensor_base_stop(pmix_peer_t *requestor, char *id);

/* The event base the monitors run on, starting the monitor thread if this
 * is the first monitor (see psensor_base_use_separate_thread). NULL if the
 * thread cannot be started. A component calls it when it hands a new
 * tracker to the monitor thread; until then pmix_psensor_base.evbase may
 * be NULL, meaning no monitor has ever started. Called only on the
 * library's progress thread, as start is. */
PMIX_EXPORT pmix_event_base_t *pmix_psensor_base_get_evbase(void);

/* Give back a reference on a peer that a component took. The last one
 * destructs the peer, which belongs to the library's progress thread, and a
 * component gives most of its references back on the monitor thread - so
 * this hands the release to the progress thread. Callable from any
 * thread. */
PMIX_EXPORT void pmix_psensor_base_release_peer(pmix_peer_t *peer);

/* Count one more monitor held by peer, unless it already holds
 * psensor_base_max_monitors_per_peer of them - then
 * PMIX_ERR_OUT_OF_RESOURCE - or its connection has closed, which is
 * PMIX_ERR_LOST_CONNECTION. A component claims before it builds a
 * tracker, and the tracker releases the claim when it is destructed; the
 * tracker retains the peer, so the peer outlives its claims. Either may
 * be called from any thread. */
PMIX_EXPORT pmix_status_t pmix_psensor_base_claim(pmix_peer_t *peer);
PMIX_EXPORT void pmix_psensor_base_unclaim(pmix_peer_t *peer);

/* Raise a monitor's alert on behalf of the peer that asked for the
 * monitor. With range PMIX_RANGE_UNDEF - no PMIX_RANGE directive - or
 * PMIX_RANGE_PROC_LOCAL it goes to that peer alone, on this node. Any
 * other range is taken as the peer's own: the event carries the peer's
 * user, and reaches only the jobs an event of the peer's would (see
 * pmix_server_event_may_reach). The caller holds a reference on
 * requestor until cbfunc runs - a monitor's tracker does.
 * *info and *ninfo are the alert's array, borrowed until cbfunc runs; the
 * array is replaced, with the entries this adds, before the event is
 * raised, so the caller frees whatever *info holds then. cbfunc is called
 * whatever the outcome once this returns PMIX_SUCCESS; on any other
 * return it is not - though an alert posted just as finalize stops the
 * progress thread is never run, as for PMIx_Notify_event. Callable from
 * the monitor thread */
PMIX_EXPORT pmix_status_t pmix_psensor_base_alert(pmix_peer_t *requestor, pmix_status_t status,
                                                  pmix_data_range_t range, pmix_info_t **info,
                                                  size_t *ninfo, pmix_op_cbfunc_t cbfunc,
                                                  void *cbdata);

END_C_DECLS
#endif
