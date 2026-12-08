/*
 * Copyright (c) 2010      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2012      Los Alamos National Security, Inc. All rights reserved.
 * Copyright (c) 2017-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2022 Nanook Consulting.  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"
#include "pmix_common.h"

#include "src/mca/psensor/base/base.h"
#include "src/mca/psensor/pset_monitor/psensor_pset_monitor.h"
#include "src/mca/ptl/ptl.h"

/*
 * Local functions
 */

static int pset_monitor_open(void);
static int pset_monitor_close(void);
static int pset_monitor_query(pmix_mca_base_module_t **module, int *priority);

pmix_psensor_pset_monitor_component_t pmix_mca_psensor_pset_monitor_component = {
    .super = {
          PMIX_MCA_BASE_VERSION(psensor),

          /* Component name and version */
          .pmix_mca_component_name = "pset_monitor",
          PMIX_MCA_BASE_MAKE_VERSION(component, PMIX_MAJOR_VERSION, PMIX_MINOR_VERSION,
                                     PMIX_RELEASE_VERSION),

          /* Component open and close functions */
          pset_monitor_open,  /* component open  */
          pset_monitor_close, /* component close */
          pset_monitor_query  /* component query */
    }
};
PMIX_MCA_BASE_COMPONENT_INIT(pmix, psensor, pset_monitor);

/**
 * component open/close/init function
 */
static int pset_monitor_open(void)
{
    PMIX_CONSTRUCT(&pmix_mca_psensor_pset_monitor_component.trackers, pmix_list_t);
    PMIX_CONSTRUCT(&pmix_mca_psensor_pset_monitor_component.perf_metric_lists, pmix_pointer_array_t);
    pmix_pointer_array_init(&pmix_mca_psensor_pset_monitor_component.perf_metric_lists, 1, INT_MAX, 1);

    return PMIX_SUCCESS;
}

static int pset_monitor_query(pmix_mca_base_module_t **module, int *priority)
{
    *priority = 5; // irrelevant
    *module = (pmix_mca_base_module_t *) &pmix_psensor_pset_monitor_module;
    return PMIX_SUCCESS;
}

/**
 *  Close all subsystems.
 */

static int pset_monitor_close(void)
{
    PMIX_LIST_DESTRUCT(&pmix_mca_psensor_pset_monitor_component.trackers);

    return PMIX_SUCCESS;
}
