#ifndef PMIX_PSENSOR_PSET_MONITOR_H
#define PMIX_PSENSOR_PSET_MONITOR_H

#include "src/include/pmix_config.h"
#include "src/include/pmix_types.h"
#include "src/class/pmix_list.h"
#include "src/include/pmix_globals.h"
#include "src/mca/psensor/psensor.h"
#include <time.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>        // syscall(), __NR_perf_event_open
#include <sys/ioctl.h>          // ioctl() for enabling/disabling counters
#include <unistd.h>             // read(), close()
#include <string.h>             // memset()
#include <stdint.h>             // uint64_t
#include <stdio.h>              // printf/debugging
#include <errno.h>              // error handling (optional)


BEGIN_C_DECLS

typedef struct {
    pmix_psensor_base_component_t super;
    bool recv_active;
    bool pstat_inited;
    pmix_list_t trackers;
    pmix_pointer_array_t perf_metric_lists;
} pmix_psensor_pset_monitor_component_t;

PMIX_EXPORT extern pmix_psensor_pset_monitor_component_t pmix_mca_psensor_pset_monitor_component;
extern pmix_psensor_base_module_t pmix_psensor_pset_monitor_module;

void pmix_psensor_pset_monitor_recv_metrics(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                                         pmix_buffer_t *buf, void *cbdata);

END_C_DECLS

#endif /* PMIX_PSENSOR_PSET_MONITOR_H */
