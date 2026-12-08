/*
 * Copyright (c) 2010      Cisco Systems, Inc.  All rights reserved.
 * Copyright (c) 2011-2012 Los Alamos National Security, LLC.  All rights
 *                         reserved.
 *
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

#include <errno.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif /* HAVE_UNISTD_H */
#ifdef HAVE_STRING_H
#    include <string.h>
#endif /* HAVE_STRING_H */
#include <pthread.h>
#include <stdio.h>
#include <event.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>

#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"
#include "src/mca/ptl/base/base.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_output.h"
#include "src/util/pmix_show_help.h"

#include "psensor_pset_monitor.h"
#include "src/mca/psensor/base/base.h"
#include "src/mca/pstat/base/base.h"

/*
 * +---------+                         +---------+
 * | Client  |                         | Server  |
 * +---------+                         +---------+
 *     |                                   |
 *     | 1. PMIx_Process_monitor_nb()      |
 *     |         -> PMIX_MONITOR_pset_monitor |
 *     |---------------------------------->|
 *     |                                   |
 *     |                             2. pset_monitor_start()  
 *     |                             - parses directives
 *     |                             - creates tracker
 *     |                             - posts receiver (only first time)
 *     |                             - add_tracker() to our list of request tracker (pmix_mca_psensor_pset_monitor_component.trackers)
 *     |                             - schedule periodic check_metrics() call to check for updates to be sent to the requestor
 *     |                                   |
 *     |                                   |
 *     |<----------------------------------|
 *     |       monitor request accepted    |
 *     |                                   |
 *     |                                   |
 *     | == Periodic Measurements Start == |
 *     |                                   |
 *     | 3a). calc_pset_monitor()             3b) calc_pset_monitor() TODO
 *     | - collects metrics                |
 *     |                                   |
 *     | 4. PMIx_Process_monitor_nb()      |
 *     |        -> PMIX_SEND_PERF_EVENT    |
 *     |---------------------------------->|
 *     |                                   |
 *     |                             5. pmix_psensor_pset_monitor_recv_metrics()
 *     |                             
 *     |                             - wraps metric in object
 *     |                             - schedules add_metric()
 *     |                                   |
 *     |                             6. add_metric()
 *     |                             - appends pmix_pset_monitor_metric_t to a list in the pmix_mca_psensor_pset_monitor_component.perf_metric_lists array
 *     |                             - each list (array entry) corresponds to a particular Proc/PSet holding all updates related to it
 *     |                             - logs metric values
 *     |                                   |
 *     |                                   |
 *     | (repeat steps 3–6 periodically)   |
 *     |                                   |
 *     |                                   |
 *     | == Periodic Measurements Stop ==  |
 *     |                                   |
 *     |                                   |
 *     | === Periodic Notify Start ===     |
 *     |                                   |
 *     |                              check_pset_monitor_metric()
 *     |                              - go through the list of metrics corresponding to the Proc/PSet specified in the request
 *     |                              - if there are new metric updates -> send_pset_monitor_metrics(): Sends update to the requestor                                 
 *     | === Periodic Notify Stop  ===     |
 *     |                                   |
 *     | 7. pset_monitor_stop()               |
 *     |---------------------------------->|
 *     |                             - schedules del_tracker()
 *     |                             - prints buffered metrics (optional)
 *     |                             - clears perf_buffer
 *     |                                   |
 *     |                                   |
 *     |<----------------------------------|
 *     |        monitoring stopped         |
 *     |                                   |
 * +---------+                         +---------+
 * |  Done   |                         |  Done   |
 * +---------+                         +---------+
 */

/* stores perf metrics for each client */

/* requests a syscall for opening pset_monitor counters */
//static long perf_event_open(struct perf_event_attr *hw_event, pid_t pid, int cpu, int group_fd, unsigned long flags);

static pmix_status_t pset_monitor_start(pmix_peer_t *requestor, pmix_status_t error,
    const pmix_info_t *monitor, const pmix_info_t directives[],
    size_t ndirs);
static pmix_status_t pset_monitor_stop(pmix_peer_t *requestor, char *id);

/* instantiate the module */
pmix_psensor_base_module_t pmix_psensor_pset_monitor_module = {.start = pset_monitor_start,
                                                            .stop = pset_monitor_stop};

/****   STATISTICS STRUCTURES  ****/
/* pmix_proc_stats_t: see include/pmix_deprecated.h */

/* metrics for tracking UPDATES of metric data */
typedef struct {
    pmix_list_item_t super;
    pmix_event_t ev;
    pmix_proc_t provider;       // The process that provided the metrics (Could be the server itself)
    pmix_proc_t monitored_proc; // The process the metrics apply to (NSPACE_INVALID if PSet monitored)
    pmix_data_range_t range;
    char *monitored_pset;       // The PSet the metrics apply to (NULL if proc monitored)
    int iteration;              // The iteration the metrics applies to (-1 if unknown)
    struct timeval timestamp;   // Timestamp for these mertics
    int64_t cycles;             // PMIX_CPU_CYCLES
    int64_t instructions;       // PMIX_INSTRUCTIONS
    int64_t cache_misses;       // PMIX_CACHE_MISSES
    int64_t branch_misses;      // PMIX_BRANCH_MISSES
    int64_t task_clock;         // PMIX_TASK_CLOCK
    float cpu_percent;          // PMIX_CPU_USAGE_PERCENT
    pmix_proc_stats_t proc_stat;
    char *counterlib_data;
    bool local;                 // Whether this represents metrics only about local procs
} pmix_pset_monitor_metric_t;

/* tracker object for tracking REQUESTS for metric data */
typedef struct {
    pmix_list_item_t super;
    pmix_peer_t *requestor;
    pmix_proc_t requestor_name;
    char *id;
    char *pset_name;
    bool event_active;
    bool sevent_active;
    pmix_event_t ev;
    pmix_event_t cdev;
    pmix_event_t sev;
    struct timeval tv;
    struct timeval sample_interval;
    struct timeval last_update;   // Timestamp of last update
    uint32_t nbeats;
    uint32_t ndrops;
    uint32_t nmissed;
    pmix_status_t error;
    pmix_data_range_t range;
    pmix_info_t *info;
    size_t ninfo;
    bool stopped;
    bool local;
    int agg_mode;

    uint32_t iteration;
    pid_t   pid;
    /* this variables is for asking metrics from another proc */
    bool is_observer;
    pmix_proc_t observer_target;
} pmix_pset_monitor_trkr_t;

static void mt_constructor(pmix_pset_monitor_metric_t *mt)
{
    memset(&mt->monitored_proc, 0, sizeof(pmix_proc_t));
    mt->monitored_pset = NULL;
    mt->counterlib_data=NULL;
    mt->iteration = -1;
    gettimeofday(&mt->timestamp, NULL);
    mt->cycles = 0;
    mt->instructions = 0;
    mt->cache_misses = 0;
    mt->branch_misses = 0;
    mt->task_clock = 0;
    mt->cpu_percent = 0;
    mt->local = true;
    /* DPP TODO */
    //PMIX_PROC_STATS_CONSTRUCT(&mt->proc_stat);
}

static void mt_destructor(pmix_pset_monitor_metric_t *mt){
    if(NULL != mt->monitored_pset){
        free(mt->monitored_pset);
    }
    if(NULL != mt->counterlib_data){
        free(mt->counterlib_data);
    }
    /* DPP TODO */
    //PMIX_PROC_STATS_DESTRUCT(&mt->proc_stat);
}
PMIX_CLASS_INSTANCE(pmix_pset_monitor_metric_t, pmix_list_item_t, mt_constructor, mt_destructor);

static void pt_constructor(pmix_pset_monitor_trkr_t *pt)
{
    pt->requestor = NULL;
    pt->id = NULL;
    pt->event_active = false;
    pt->sevent_active = false;
    pt->tv.tv_sec = 0;
    pt->tv.tv_usec = 0;
    pt->sample_interval.tv_sec = 0;
    pt->sample_interval.tv_usec = 0;
    pt->nbeats = 0;
    pt->ndrops = 0;
    pt->nmissed = 0;
    pt->error = PMIX_SUCCESS;
    pt->range = PMIX_RANGE_NAMESPACE;
    pt->info = NULL;
    pt->ninfo = 0;
    pt->stopped = false;
    pt->pset_name = NULL;
    pt->is_observer = false;
    pt->local = true;
    memset(&pt->observer_target, 0, sizeof(pmix_proc_t));
    gettimeofday(&pt->last_update, NULL);
}
static void pt_destructor(pmix_pset_monitor_trkr_t *pt)
{
    if (NULL != pt->requestor) {
        PMIX_RELEASE(pt->requestor);
    }
    if (NULL != pt->id) {
        free(pt->id);
    }
    if (pt->event_active) {
        pmix_event_del(&pt->ev);
    }
    if (pt->sevent_active) {
        pmix_event_del(&pt->sev);
    }
    if (NULL != pt->info) {
        PMIX_INFO_FREE(pt->info, pt->ninfo);
    }
}
PMIX_CLASS_INSTANCE(pmix_pset_monitor_trkr_t, pmix_list_item_t, pt_constructor, pt_destructor);

/* define a local caddy */
typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_peer_t *requestor;
    char *id;
} pset_monitor_caddy_t;
static void cd_con(pset_monitor_caddy_t *p)
{
    p->requestor = NULL;
    p->id = NULL;
}
static void cd_des(pset_monitor_caddy_t *p)
{
    if (NULL != (p->requestor)) {
        PMIX_RELEASE(p->requestor);
    }
    if (NULL != p->id) {
        free(p->id);
    }
}
PMIX_CLASS_INSTANCE(pset_monitor_caddy_t, pmix_object_t, cd_con, cd_des);

typedef struct {
    pmix_object_t super;
    pmix_event_t ev;
    pmix_peer_t *peer;

    pmix_info_t *info;   /* array of metrics */
    size_t ninfo;        /* number of metrics */
} pmix_psensor_metric_t;
static void bcon(pmix_psensor_metric_t *p)
{
    p->peer = NULL;
}
static void bdes(pmix_psensor_metric_t *p)
{
    if (NULL != p->peer) {
        PMIX_RELEASE(p->peer);
    }
}
PMIX_CLASS_INSTANCE(pmix_psensor_metric_t, pmix_object_t, bcon, bdes);



static void check_pset_monitor_metric(int fd, short dummy, void *arg);
void print_info_elements(pmix_info_t *info, size_t ninfo);
void send_pset_monitor_metrics(pmix_pset_monitor_trkr_t *trk, pmix_pset_monitor_metric_t * metrics);
static void sample_pset_monitor_metric(int fd, short dummy, void *cbdata);

static void monitor_cbfunc(pmix_status_t status, pmix_info_t info[], size_t ninfo, void *cbdata, pmix_release_cbfunc_t release_fn, void *release_cbdata){
    PMIX_HIDE_UNUSED_PARAMS(info, ninfo, cbdata);

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output, "monitor_cbfunc called with status %d", status);
    if(NULL != release_fn){
        release_fn(release_cbdata);
    }
    return;
}

static void add_tracker(int sd, short flags, void *cbdata)
{   
    pmix_pset_monitor_trkr_t *pt = (pmix_pset_monitor_trkr_t *) cbdata;
    
    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:add_tracker called for requestor %s:%d and monitoring target '%s:%d' / PSET '%s' -> Will periodically call check_pset_monitor_metric to notify requestor about metric updates (%ld infos)",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        pt->requestor->info->pname.nspace, pt->requestor->info->pname.rank,
        pt->observer_target.nspace, pt->observer_target.rank, (NULL == pt->pset_name ? "NULL" : pt->pset_name), pt->ninfo);

    PMIX_ACQUIRE_OBJECT(pt);
    PMIX_HIDE_UNUSED_PARAMS(sd, flags);

    /* add the tracker to our list */
    pmix_list_append(&pmix_mca_psensor_pset_monitor_component.trackers, &pt->super);

    /* setup the update event */
    pmix_event_evtimer_set(pmix_psensor_base.evbase, &pt->ev, check_pset_monitor_metric, pt);
    pmix_event_evtimer_add(&pt->ev, &pt->tv);
    pt->event_active = true;

    if(0 < pt->sample_interval.tv_sec){
        pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:add_tracker: Staring Sampling with interval = %d",
        pmix_globals.myid.nspace, pmix_globals.myid.rank, pt->sample_interval.tv_sec);

        /* setup the sampling event */
        pmix_event_evtimer_set(pmix_psensor_base.evbase, &pt->sev, sample_pset_monitor_metric, pt);
        pmix_event_evtimer_add(&pt->sev, &pt->sample_interval);
        pt->sevent_active = true;
    }
}

/* starts performance monitoring for a client request.
 * initializes a tracker object based on received directives and sets up a receiver for incoming metrics.
 */
static pmix_status_t pset_monitor_start(pmix_peer_t *requestor, pmix_status_t error,
                                     const pmix_info_t *monitor, const pmix_info_t directives[],
                                     size_t ndirs)
{
    pmix_pset_monitor_trkr_t *pt;
    size_t n;
    pmix_ptl_posted_recv_t *rcv;
    pmix_namespace_t *nptr, *ns;
    pmix_pset_t *pset;
    pmix_status_t rc;

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
                         "[%s:%d] sensor:pset_monitor_start called for requestor %s:%d with %ld infos",
                         pmix_globals.myid.nspace, pmix_globals.myid.rank,
                         requestor->info->pname.nspace, requestor->info->pname.rank, ndirs);
    
    /* ensure receiver is set up to handle incoming metric data */
    if (!pmix_mca_psensor_pset_monitor_component.pstat_inited) {
        pmix_pstat.init();
    }

    /* ensure receiver is set up to handle incoming metric data */
    if (!pmix_mca_psensor_pset_monitor_component.recv_active) {
        rcv = PMIX_NEW(pmix_ptl_posted_recv_t);
        rcv->tag = PMIX_PTL_TAG_PSET_MONITOR;

        /* assign the receiver callback to handle incoming metrics */
        rcv->cbfunc = pmix_psensor_pset_monitor_recv_metrics;

        /* add the receiver to the list of posted receivers */
        pmix_list_prepend(&pmix_ptl_base.posted_recvs, &rcv->super);
        pmix_mca_psensor_pset_monitor_component.recv_active = true;
        printf("[SERVER-DEBUG] recv_active set to TRUE, receiver registered for tag PSET_MONITOR\n"); fflush(stdout);
    }

    /* the host delivers a PSet metric update (DPP): process it like the
     * metrics a client sends with PMIX_PTL_TAG_PSET_MONITOR */
    if (0 == strcmp(monitor->key, PMIX_SEND_PSET_MONITOR) && requestor == pmix_globals.mypeer) {
        pmix_buffer_t *buf = PMIX_NEW(pmix_buffer_t);

        if (NULL == buf) {
            return PMIX_ERR_NOMEM;
        }
        PMIX_BFROPS_PACK(rc, requestor, buf, &ndirs, 1, PMIX_SIZE);
        if (PMIX_SUCCESS == rc && 0 < ndirs) {
            PMIX_BFROPS_PACK(rc, requestor, buf, directives, ndirs, PMIX_INFO);
        }
        if (PMIX_SUCCESS == rc) {
            pmix_psensor_pset_monitor_recv_metrics(requestor, NULL, buf, NULL);
        } else {
            PMIX_ERROR_LOG(rc);
        }
        PMIX_RELEASE(buf);
        return rc;
    }

    /* if they didn't ask for pset_monitor monitoring, then nothing for us to do */
    if (0 != strcmp(monitor->key, PMIX_MONITOR_PSET)) {
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

     /* initialize the metric buffer and tracking object for this client */
    pt = PMIX_NEW(pmix_pset_monitor_trkr_t);

    PMIX_RETAIN(requestor);
    pt->requestor = requestor;
    PMIX_PROC_CONSTRUCT(&pt->requestor_name);
    PMIX_LOAD_PROCID(&pt->requestor_name, requestor->info->pname.nspace, requestor->info->pname.rank); 
    pt->error = error;

    /* check the directives to see what they want monitored */
    for (n = 0; n < ndirs; n++) {
        if (0 == strcmp(directives[n].key, PMIX_MONITOR_UPDATE_INTERVAL)) {
            pt->tv.tv_sec = directives[n].value.data.uint32;
        } else if (0 == strcmp(directives[n].key, PMIX_MONITOR_SAMPLE_INTERVAL)) {
            pt->sample_interval.tv_sec = directives[n].value.data.uint32;
        } else if (0 == strcmp(directives[n].key, PMIX_MONITOR_PSET_DROPS)) {
            pt->ndrops = directives[n].value.data.uint32;
        } else if (0 == strcmp(directives[n].key, PMIX_RANGE)) {
            pt->range = directives[n].value.data.range;
        } else if (0 == strcmp(directives[n].key, PMIX_MONITOR_PROC_NAME)) {
            pt->is_observer = true;
            PMIX_PROC_LOAD(&pt->observer_target, directives[n].value.data.proc->nspace, directives[n].value.data.proc->rank);
        } else if (0 == strcmp(directives[n].key, PMIX_MONITOR_PSET_NAME)) {
            pt->pset_name = strdup(directives[n].value.data.string);
        }else if (0 == strcmp(directives[n].key, PMIX_MONITOR_ID)){
            pt->id = strdup(directives[n].value.data.string);
        }
    }

    /* if no sample interval was provided, reject the request */
    if (0 == pt->tv.tv_sec) {
        PMIX_RELEASE(pt);
        return PMIX_ERR_BAD_PARAM;
    }

    /* If no monitor target was provided, reject the request */
    if(PMIX_NSPACE_INVALID(pt->observer_target.nspace) && NULL == pt->pset_name){
        PMIX_RELEASE(pt);
        return PMIX_ERR_BAD_PARAM;
    }

    pt->ninfo = ndirs;
    PMIX_INFO_CREATE(pt->info, ndirs);
    for(n = 0; n < ndirs; n++){
        PMIX_INFO_XFER(&pt->info[n], &directives[n]);
    }

    /* If they did not explicitely request local data check if it involves remote procs */
    if(pt->range != PMIX_RANGE_LOCAL){
        /* See if this Pset contains remote procs */
        if(NULL != pt->pset_name ){
            pmix_output_verbose(1, pmix_psensor_base_framework.framework_output, "sensor:pset_monitor_start Check if pset is local1");
            bool found = false;
            pset = NULL;
            PMIX_LIST_FOREACH(pset, &pmix_server_globals.psets, pmix_pset_t) {
                if(0 != strcmp(pset->name, pt->pset_name)){
                    continue;
                }
                found = true;

                /* No monitoring for empty set */
                if(pset->nmembers < 1){
                    PMIX_RELEASE(pt);
                    return PMIX_ERR_BAD_PARAM;
                }


                /* Find nspace tracker - for now assume all procs in Pset are from same Nspace */
                nptr = NULL;
                PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                    if (0 == strcmp(pset->members[0].nspace, ns->nspace)) {
                        nptr = ns;
                        break;
                    }
                }
                /* We don't know about this nspace */
                if (NULL == nptr) {
                    PMIX_RELEASE(pt);
                    return PMIX_ERR_BAD_PARAM;
                }
                if (0 == nptr->nlocalprocs) {
                    pt->local = false;
                    break;
                }
                pmix_output_verbose(1, pmix_psensor_base_framework.framework_output, "sensor:pset_monitor_start Check if pset is local2");
                for(n = 0; n < pset->nmembers; n++){
                    /* TODO: Maybe later we can trade space for runtime by saving the local proc names in the tracker */
                    pmix_rank_info_t *rinfo;
                    bool proc_found = false;
                    PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {    
                        if (pset->members[n].rank == rinfo->pname.rank) {
                            proc_found = true; 
                            break;
                        }
                    }
                    if(!proc_found){
                        pt->local = false;
                        break;
                    }
                }
            }
            /* We couldnt find the PSet */
            if(!found){
                PMIX_RELEASE(pt);
                return PMIX_ERR_BAD_PARAM;        
            }
        }else{
            nptr = NULL;
            PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                if (0 == strcmp(pt->observer_target.nspace, ns->nspace)) {
                    nptr = ns;
                    break;
                }
            }
            /* We don't know about this nspace */
            if (NULL == nptr) {
                PMIX_RELEASE(pt);
                return PMIX_ERR_BAD_PARAM;
            }
            if (0 == nptr->nlocalprocs) {
                pt->local = false;
            }else{
                /* TODO: Maybe later we can trade space for runtime by saving the local proc names in the tracker */
                pmix_rank_info_t *rinfo;
                bool proc_found = false;
                PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {    
                    if (pt->observer_target.rank == rinfo->pname.rank) {
                        proc_found = true; 
                        break;
                    }
                }
                if(!proc_found){
                    pt->local = false;
                }
            }
        }

        /* Request invloves remote processes: Ask the host envirnment for help */
        if(!pt->local && !(0 == strcmp(pmix_globals.myid.nspace, requestor->info->pname.nspace) && pmix_globals.myid.rank == requestor->info->pname.rank) ){
            char filename[256];
            char host[64];
            gethostname(host, 63);
            sprintf(filename, "/opt/hpc/build/%s-test.txt", host);
            FILE *f = fopen(filename, "w+");
            fprintf(f, "[%s:%d] sensor:pset_monitor_start for requestor %s:%d - Asking host server for help\n",
                pmix_globals.myid.nspace, pmix_globals.myid.rank,
                requestor->info->pname.nspace, requestor->info->pname.rank);
            fclose(f);
            pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
                "[%s:%d] sensor:pset_monitor_start for requestor %s:%d - Asking host server for help",
                pmix_globals.myid.nspace, pmix_globals.myid.rank,
                requestor->info->pname.nspace, requestor->info->pname.rank);
            if(NULL == pmix_host_server.monitor){
                PMIX_RELEASE(pt);
                PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
                return PMIX_ERR_NOT_SUPPORTED;
            }
            if(PMIX_SUCCESS != (rc = pmix_host_server.monitor(&pt->requestor_name, monitor, error, directives, ndirs, monitor_cbfunc, (void *)pt))){
                PMIX_RELEASE(pt);
                PMIX_ERROR_LOG(rc);
                return rc;
            }
        }
    }

    /* schedule tracker addition in the sensor event loop */
    pmix_event_assign(&pt->cdev, pmix_psensor_base.evbase, -1, EV_WRITE, add_tracker, pt);
    PMIX_POST_OBJECT(pt);
    pmix_event_active(&pt->cdev, EV_WRITE, 1);

    return PMIX_SUCCESS;
}

static void del_tracker(int sd, short flags, void *cbdata)
{
    pset_monitor_caddy_t *cd = (pset_monitor_caddy_t *) cbdata;
    pmix_pset_monitor_trkr_t *pt, *ftnext;

    PMIX_ACQUIRE_OBJECT(cd);
    PMIX_HIDE_UNUSED_PARAMS(sd, flags);

    /* remove the tracker from our list */
    PMIX_LIST_FOREACH_SAFE (pt, ftnext, &pmix_mca_psensor_pset_monitor_component.trackers,
                            pmix_pset_monitor_trkr_t) {
        if (pt->requestor != cd->requestor) {
            continue;
        }
        if (NULL == cd->id || (NULL != pt->id && 0 == strcmp(pt->id, cd->id))) {
            pmix_list_remove_item(&pmix_mca_psensor_pset_monitor_component.trackers, &pt->super);
            PMIX_RELEASE(pt);
        }
    }
    PMIX_RELEASE(cd);
}

/* stops monitoring for the given requestor and ID.
 * schedules tracker removal in the sensor thread, then prints and clears buffered metrics (optional).
 */
static pmix_status_t pset_monitor_stop(pmix_peer_t *requestor, char *id)
{
    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:pset_monitor_stop called for requestor %s:%d",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        requestor->info->pname.nspace, requestor->info->pname.rank);

    pset_monitor_caddy_t *cd;

    if (NULL == pmix_psensor_base.evbase) {
        /* no monitor has ever started, or the framework has closed -
         * either way there is nothing to stop. Assigning the event to a
         * NULL base would only get it dropped by libevent with an
         * "event has no event_base set" warning (and leak the caddy) */
        return PMIX_SUCCESS;
    }

    cd = PMIX_NEW(pset_monitor_caddy_t);
    PMIX_RETAIN(requestor);
    cd->requestor = requestor;
    if (NULL != id) {
        cd->id = strdup(id);
    }

    /* need to push into our event base to remove this from our trackers */
    pmix_event_assign(&cd->ev, pmix_psensor_base.evbase, -1, EV_WRITE, del_tracker, cd);
    PMIX_POST_OBJECT(cd);
    pmix_event_active(&cd->ev, EV_WRITE, 1);


    return PMIX_SUCCESS;
}

static void opcbfunc(pmix_status_t status, void *cbdata)
{
    pmix_info_caddy_t *ixfer = (pmix_info_caddy_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(status);
    if(0 < ixfer->ninfo){
        PMIX_INFO_FREE(ixfer->info, ixfer->ninfo);
    }
    PMIX_RELEASE(ixfer);
}

#define AGG_INIT 0
#define AGG_AVG 1
#define AGG_MIN 2
#define AGG_MAX 3

#define AGG(op, in, out, num)  \
    do {                        \
        if ((op) == AGG_MIN) {   \
            if ((in) < (out)) (out) = (in); \
        } else if ((op) == AGG_MAX) { \
            if ((in) > (out)) (out) = (in); \
        } else if ((op) == AGG_AVG) { \
            (out) += ((in)); /* Sum for averaging */ \
        } else if ((op) == AGG_INIT){ \
            (out) = (in); \
        }                         \
    } while(0)



/* insert pset_monitor metrics into the matching list in the pmix_mca_psensor_pset_monitor_component.perf_metric_lists array.
 * if there is no list corresponding to the monitored Proc/PSet a new one is inserted into the array
 */
static void add_metric(int sd, short args, void *cbdata)
{
    pmix_pset_monitor_metric_t *new_metric = (pmix_pset_monitor_metric_t *) cbdata;
    pmix_pset_monitor_metric_t *metrics_it;

    pmix_list_t *metric_list = NULL;
    pmix_list_t *metric_list_it;

    PMIX_ACQUIRE_OBJECT(new_metric);
    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "sensor:add_metric call for provider");

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:add_metric call for provider %s:%d and monitored proc %s:%d",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        new_metric->provider.nspace, new_metric->provider.rank,
        new_metric->monitored_proc.nspace, new_metric->monitored_proc.rank);

    /* Go over the array of metric lists and find the one corresponding to the proc/pset of the new metric value
       If there is no such list yet add a new one 
    */
    for(int i = 0; i < pmix_mca_psensor_pset_monitor_component.perf_metric_lists.size; i++){
        metric_list_it = (pmix_list_t *) pmix_pointer_array_get_item(&pmix_mca_psensor_pset_monitor_component.perf_metric_lists, i);
        if(NULL == metric_list_it){
            continue;
        }
        metrics_it = (pmix_pset_monitor_metric_t *) pmix_list_get_first(metric_list_it);
        //pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        //    "[%s:%d] sensor:add_metric check %s:%d vs %s:%d",
        //    pmix_globals.myid.nspace, pmix_globals.myid.rank,
        //    new_metric->monitored_proc.nspace, new_metric->monitored_proc.rank,
        //    metrics_it->monitored_proc.nspace, metrics_it->monitored_proc.rank);

        if( (new_metric->local == metrics_it->local) && 
            (
                (
                    NULL != new_metric->monitored_pset && 
                    NULL != metrics_it->monitored_pset && 
                    0 == strcmp(new_metric->monitored_pset, metrics_it->monitored_pset) 
                ) ||
                (
                    !PMIX_NSPACE_INVALID(new_metric->monitored_proc.nspace) && 
                    !PMIX_NSPACE_INVALID(metrics_it->monitored_proc.nspace) &&  
                    PMIX_CHECK_PROCID(&new_metric->monitored_proc, &metrics_it->monitored_proc)
                )
            )
        ){
            
            metric_list = metric_list_it;
            break;
        }
    }
    if(NULL == metric_list){
        metric_list = PMIX_NEW(pmix_list_t);
        pmix_pointer_array_add(&pmix_mca_psensor_pset_monitor_component.perf_metric_lists, metric_list);
    }

    /* Append the new metric */
    pmix_list_append(metric_list, &new_metric->super);
}




/* this function automatically gets periodically called
 * by the event library so we can sample proc data
 */
static void sample_pset_monitor_metric(int fd, short dummy, void *cbdata)
{
    pmix_pset_monitor_trkr_t *pt = (pmix_pset_monitor_trkr_t *) cbdata;
    pmix_list_t *metric_list_it, *metric_list = NULL;
    pmix_pset_monitor_metric_t *new_metric;
    pmix_namespace_t *nptr, *ns;
    pmix_proc_t *sample_procs;
    pmix_pset_t *pset;
    pmix_info_t optional;
    int i, nprocs, nlocalprocs;
    pmix_status_t rc;
    pmix_kval_t *kv;

    PMIX_ACQUIRE_OBJECT(pt);
    PMIX_HIDE_UNUSED_PARAMS(fd, dummy);

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:sample_pset_monitor_metric called for requestor %s:%d and monitor target %s:%d / pset %s",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        pt->requestor->info->pname.nspace, pt->requestor->info->pname.rank,
        pt->observer_target.nspace, pt->observer_target.rank, (NULL == pt->pset_name ? "NULL" : pt->pset_name));

    sample_procs = NULL;
    if(!PMIX_NSPACE_INVALID(pt->observer_target.nspace)){
        sample_procs = &pt->observer_target;
        nprocs = 1;
    }else if(NULL != pt->pset_name){
        pset = NULL;
        PMIX_LIST_FOREACH(pset, &pmix_server_globals.psets, pmix_pset_t) {
            if(0 == strcmp(pset->name, pt->pset_name)){
                sample_procs = pset->members;
                nprocs = pset->nmembers;
                break;
            }
        }
    }

    if(NULL == sample_procs){
        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        return;
    }
    
    pmix_proc_stats_t *stats = (pmix_proc_stats_t *) malloc( sizeof(pmix_proc_stats_t) * nprocs);
    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    nlocalprocs = 0;
    int j = 0;
    for(size_t i = 0; i < nprocs; i++){

        /* First check if this is a local proc */
        nptr = NULL;
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(sample_procs[i].nspace, ns->nspace)) {
                nptr = ns;
                break;
            }
        }
        /* We don't know about this nspace */
        if (NULL == nptr) {
            continue;
        }
        if (0 == nptr->nlocalprocs) {
            continue;;
        }else{
            /* TODO: Maybe later we can trade space for runtime by saving the local proc names in the tracker */
            pmix_rank_info_t *rinfo;
            bool proc_found = false;
            PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {    
                if (sample_procs[i].rank == rinfo->pname.rank) {
                    proc_found = true; 
                    break;
                }
            }
            if(!proc_found){
                continue;
            }
        }

        /* It is a local proc - fetch its pid*/
        nlocalprocs++;

        pmix_cb_t cb2;
        pid_t pid;
        PMIX_CONSTRUCT(&cb2, pmix_cb_t);
        cb2.proc = (pmix_proc_t*)&sample_procs[i];
        cb2.key = PMIX_PROC_PID;
        cb2.info = &optional;
        cb2.ninfo = 1;
        if(NULL == pmix_get_peer_object(&sample_procs[i])){
            PMIX_ERROR_LOG(PMIX_ERROR);
        }
        PMIX_GDS_FETCH_KV(rc, pmix_get_peer_object(&sample_procs[i]), &cb2);
        if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
            kv = (pmix_kval_t*)pmix_list_remove_first(&cb2.kvs);
            if (NULL != kv) { // should never be NULL
                PMIX_VALUE_GET_NUMBER(rc, kv->value, pid, pid_t);
                PMIX_RELEASE(kv);
                if (PMIX_SUCCESS != rc) {
                    PMIX_ERROR_LOG(rc);
                    pid = -1;
                }
            } else {
                PMIX_ERROR_LOG(PMIX_ERR_NOT_FOUND);
                pid = -1;
            }
        } else {
            pid = -1;
            PMIX_ERROR_LOG(rc);
        }
        PMIX_DESTRUCT(&cb2);

        /* get the proc stats for this pid */
        /* DPP TODO: adapt to pstat changes */
        //rc = pmix_pstat.query(pid, &stats[j], NULL);
        pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:sample_pset_monitor_metric pstat.query returned %d for proc %s:%d pid %d vals: %f",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            rc, sample_procs[i].nspace, sample_procs[i].rank, pid, stats[j].pss);
        j++;
    }

    if(0 == nlocalprocs){
        return;
    }

    new_metric = (pmix_pset_monitor_metric_t *) PMIX_NEW(pmix_pset_monitor_metric_t);
    PMIX_PROC_LOAD(&new_metric->provider, pmix_globals.myid.nspace, pmix_globals.myid.rank);

    if(NULL != pset){
        new_metric->monitored_pset = strdup(pset->name);
    }else{
        PMIX_PROC_LOAD(&new_metric->monitored_proc, pt->observer_target.nspace, pt->observer_target.rank);
    }

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:sample_pset_monitor_metric nlocal = %d",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        nlocalprocs);

    int num = 0;
    bool first = true;
    int agg_mode  = AGG_AVG; // TODO: use user provided mode
    for(size_t i = 0; i < nlocalprocs; i++){
        if(first){
            new_metric->proc_stat = stats[i];
            first = false;
            pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
                "[%s:%d] sensor:sample_pset_monitor_metric nlocal = %d",
                pmix_globals.myid.nspace, pmix_globals.myid.rank,
                nlocalprocs);
        }else{
            AGG(agg_mode, stats[i].num_threads, new_metric->proc_stat.num_threads, nlocalprocs);
            AGG(agg_mode, stats[i].peak_vsize, new_metric->proc_stat.peak_vsize, nlocalprocs);
            AGG(agg_mode, stats[i].percent_cpu, new_metric->proc_stat.percent_cpu, nlocalprocs);
            AGG(agg_mode, stats[i].priority, new_metric->proc_stat.priority, nlocalprocs);
            AGG(agg_mode, stats[i].processor, new_metric->proc_stat.processor, nlocalprocs);
            AGG(agg_mode, stats[i].pss, new_metric->proc_stat.pss, nlocalprocs);
            AGG(agg_mode, stats[i].rss, new_metric->proc_stat.rss, nlocalprocs);
            AGG(agg_mode, stats[i].vsize, new_metric->proc_stat.vsize, nlocalprocs);
        }
    }

    if(agg_mode == AGG_AVG){
        new_metric->proc_stat.num_threads /= nlocalprocs;
        new_metric->proc_stat.peak_vsize /= nlocalprocs;
        new_metric->proc_stat.percent_cpu /= nlocalprocs;
        new_metric->proc_stat.priority /= nlocalprocs;
        new_metric->proc_stat.processor /= nlocalprocs;
        new_metric->proc_stat.pss /= nlocalprocs;
        new_metric->proc_stat.rss /= nlocalprocs;
        new_metric->proc_stat.vsize /= nlocalprocs;
    }
    
    /* activate the event, triggering add_metric() asynchronously */
    pmix_event_assign(&new_metric->ev, pmix_psensor_base.evbase, -1, EV_WRITE, add_metric, new_metric);
    PMIX_POST_OBJECT(new_metric);
    pmix_event_active(&new_metric->ev, EV_WRITE, 1);

    /* renew the sampling event */
    pmix_event_evtimer_set(pmix_psensor_base.evbase, &pt->sev, sample_pset_monitor_metric, pt);
    pmix_event_evtimer_add(&pt->sev, &pt->sample_interval);
    pt->event_active = true;    

}
/* this function automatically gets periodically called
 * by the event library so we can check on the state
 * of the various procs we are monitoring and send updates
 */
static void check_pset_monitor_metric(int fd, short dummy, void *cbdata)
{
    pmix_pset_monitor_trkr_t *pt = (pmix_pset_monitor_trkr_t *) cbdata;
    pmix_list_t *metric_list_it, *metric_list = NULL;
    pmix_pset_monitor_metric_t *metrics_it, *metrics;
    int i;

    PMIX_ACQUIRE_OBJECT(pt);
    PMIX_HIDE_UNUSED_PARAMS(fd, dummy);

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:check_pset_monitor_metric called for requestor %s:%d and monitor target %s:%d / pset %s with %ld infos",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        pt->requestor->info->pname.nspace, pt->requestor->info->pname.rank,
        pt->observer_target.nspace, pt->observer_target.rank, (NULL == pt->pset_name ? "NULL" : pt->pset_name), pt->ninfo);


    /* Find the metric list for this monitored PSet/Proc */
    for(i = 0; i < pmix_mca_psensor_pset_monitor_component.perf_metric_lists.size; i++){

        if(NULL == (metric_list_it = (pmix_list_t *) pmix_pointer_array_get_item(&pmix_mca_psensor_pset_monitor_component.perf_metric_lists, i))){
            continue;
        }
        metrics_it = (pmix_pset_monitor_metric_t *) pmix_list_get_first(metric_list_it);
        if(
            (   (pt->local == metrics_it->local) && 
                (
                    (
                        NULL != pt->pset_name && 
                        NULL != metrics_it->monitored_pset && 
                        0 == strcmp(pt->pset_name, metrics_it->monitored_pset) &&
                        pt->local == metrics_it->local)
                    ) ||
                    (   !PMIX_NSPACE_INVALID(pt->observer_target.nspace) && 
                        !PMIX_NSPACE_INVALID(metrics_it->monitored_proc.nspace) && 
                        PMIX_CHECK_PROCID(&pt->observer_target, &metrics_it->monitored_proc) &&
                        pt->local == metrics_it->local
                    )
                )
            )
        {
            metric_list = metric_list_it;
            break;
        }
    }

    if(NULL == metric_list){
        pmix_output_verbose(5, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:check_pset_monitor_metric didnt find metrics of proc %s:%d / Pset %s to send to proc %s:%d",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            pt->observer_target.nspace, pt->observer_target.rank, (NULL == pt->pset_name ? "NULL" : pt->pset_name),
            pt->requestor->info->pname.nspace, pt->requestor->info->pname.rank);

            /* reset the timer */
            pmix_event_evtimer_add(&pt->ev, &pt->tv);

            return;
    }

    /* TODO: Right now we send the newest metric update. Later we maybe send averages over last few metric updates */
    metrics = (pmix_pset_monitor_metric_t *) pmix_list_get_last(metric_list);

    /* send the latest iteration metrics to clients */
    if (timercmp(&pt->last_update, &metrics->timestamp, <)) { 
        pmix_output_verbose(5, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:check_pset_monitor_metric sending metrics of proc %s:%d / PSet %s to proc %s:%d",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            pt->observer_target.nspace, pt->observer_target.rank, (NULL == pt->pset_name ? "NULL" : pt->pset_name),
            pt->requestor->info->pname.nspace, pt->requestor->info->pname.rank);
        
        send_pset_monitor_metrics(pt, metrics);
        pt->last_update = metrics->timestamp;
    
    }else{
        pmix_output_verbose(5, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:check_pset_monitor_metric NOT sending metrics of proc %s:%d / pset %s to proc %s:%d: NO UPDATES FOUND",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            pt->observer_target.nspace, pt->observer_target.rank, (NULL == pt->pset_name ? "NULL" : pt->pset_name),
            pt->requestor->info->pname.nspace, pt->requestor->info->pname.rank);
    }
    
    /* reset the timer */
    pmix_event_evtimer_add(&pt->ev, &pt->tv);
}


/* receives (the mectics that comes from notify event function in client side) a performance metrics from a client.
 * creates a metric object and schedules it to be processed in the sensor event loop.
 */
void pmix_psensor_pset_monitor_recv_metrics(struct pmix_peer_t *peer, pmix_ptl_hdr_t *hdr,
                                       pmix_buffer_t *buf, void *cbdata)
{
    pmix_pset_monitor_metric_t *new_metric;
    pmix_status_t rc;
    pmix_info_t *info;
    pmix_pset_t *pset;
    pmix_namespace_t *nptr, *ns;
    PMIX_HIDE_UNUSED_PARAMS(hdr, buf, cbdata);

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:recv_metrics called for peer %s:%d",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        peer->info->pname.nspace, peer->info->pname.rank);


    size_t ndirs;
    int32_t n = 1;
    PMIX_BFROPS_UNPACK(rc, peer, buf, &ndirs, &n, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
        return;
    }

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:recv_metrics unpack %ld infos for peer %s:%d",
        pmix_globals.myid.nspace, pmix_globals.myid.rank, ndirs,
        peer->info->pname.nspace, peer->info->pname.rank);

    /* unpack each metric */
    PMIX_INFO_CREATE(info, ndirs);
    PMIX_BFROPS_UNPACK(rc, peer, buf, info, (int32_t *) &ndirs, PMIX_INFO);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }

    new_metric = (pmix_pset_monitor_metric_t *) PMIX_NEW(pmix_pset_monitor_metric_t);
    PMIX_PROC_LOAD(&new_metric->provider, peer->info->pname.nspace, peer->info->pname.rank);
    for(size_t i = 0; i < ndirs; i++){

        pmix_output_verbose(40, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:pmix_psensor_pset_monitor_recv_metrics received metric from proc %s:%d: %s",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            peer->info->pname.nspace, peer->info->pname.rank, info[i].key);

        if(PMIX_CHECK_KEY(&info[i], "PMIX_CPU_CYCLES")){
            new_metric->cycles = info[i].value.data.uint64;
        }
        if(PMIX_CHECK_KEY(&info[i], "PMIX_INSTRUCTIONS")){
            new_metric->instructions = info[i].value.data.uint64;
        }
        if(PMIX_CHECK_KEY(&info[i], "PMIX_CACHE_MISSES")){
            new_metric->cache_misses = info[i].value.data.uint64;
        }
        if(PMIX_CHECK_KEY(&info[i], "PMIX_BRANCH_MISSES")){
            new_metric->branch_misses = info[i].value.data.uint64;
        }
        if(PMIX_CHECK_KEY(&info[i], "PMIX_TASK_CLOCK")){
            new_metric->task_clock = info[i].value.data.uint64;
        }
        if(PMIX_CHECK_KEY(&info[i], "ITERATION")){
            new_metric->iteration = info[i].value.data.uint64;
        }
        if(PMIX_CHECK_KEY(&info[i], "PMIX_CPU_USAGE_PERCENT")){
            new_metric->cpu_percent = info[i].value.data.fval;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_MONITOR_PROC_NAME)){
            PMIX_PROC_LOAD(&new_metric->monitored_proc, info[i].value.data.proc->nspace, info[i].value.data.proc->rank);
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_MONITOR_PSET_NAME)){
            new_metric->monitored_pset = strdup(info[i].value.data.string);
        }
        if(PMIX_CHECK_KEY(&info[i], "counterlib_data")){
            new_metric->counterlib_data = strdup(info[i].value.data.string);
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_RANGE)){
            new_metric->range = info[i].value.data.range;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_OS_STATE)){
            new_metric->proc_stat.state = info[i].value.data.string[0];
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_TIME)){
           new_metric->proc_stat.time.tv_sec = info[i].value.data.time;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_PERCENT_CPU)){
            new_metric->proc_stat.percent_cpu = info[i].value.data.fval;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_PRIORITY)){
            new_metric->proc_stat.priority = info[i].value.data.int32;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_NUM_THREADS)){
            new_metric->proc_stat.num_threads = info[i].value.data.uint16;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_PSS)){
            new_metric->proc_stat.pss = info[i].value.data.fval;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_VSIZE)){
            new_metric->proc_stat.vsize = info[i].value.data.fval;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_RSS)){
            new_metric->proc_stat.rss = info[i].value.data.fval;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_PEAK_VSIZE)){
            new_metric->proc_stat.peak_vsize = info[i].value.data.fval;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_CPU)){
            new_metric->proc_stat.processor = info[i].value.data.uint16;
        }
        if(PMIX_CHECK_KEY(&info[i], PMIX_PROC_SAMPLE_TIME)){
            new_metric->proc_stat.sample_time.tv_sec = info[i].value.data.time;
        }
    }


    if(PMIX_NSPACE_INVALID(new_metric->monitored_proc.nspace) && NULL == new_metric->monitored_pset){
        pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:pmix_psensor_pset_monitor_recv_metrics received invalid metric update from proc %s:%d",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            peer->info->pname.nspace, peer->info->pname.rank);

        PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
        PMIX_RELEASE(new_metric);
        PMIX_INFO_FREE(info, ndirs);
        return;
    }

    new_metric->local = true;
    /* If they did not explicitely sent local data check if it involves remote procs */
    if(new_metric->range != PMIX_RANGE_LOCAL){
        /* See if this Pset contains remote procs */
        if(NULL != new_metric->monitored_pset ){
            bool found = false;
            pset = NULL;
            PMIX_LIST_FOREACH(pset, &pmix_server_globals.psets, pmix_pset_t) {
                if(0 != strcmp(pset->name, new_metric->monitored_pset)){
                    continue;
                }
                found = true;

                /* No monitoring for empty set */
                if(pset->nmembers < 1){
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    PMIX_RELEASE(new_metric);
                    return;
                }


                /* Find nspace tracker - for now assume all procs in Pset are from same Nspace */
                nptr = NULL;
                PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                    if (0 == strcmp(pset->members[0].nspace, ns->nspace)) {
                        nptr = ns;
                        break;
                    }
                }
                /* We don't know about this nspace */
                if (NULL == nptr) {
                    PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                    PMIX_RELEASE(new_metric);
                    return;
                }
                if (0 == nptr->nlocalprocs) {
                    new_metric->local = false;
                    break;
                }
                for(n = 0; n < pset->nmembers; n++){
                    /* TODO: Maybe later we can trade space for runtime by saving the local proc names in the tracker */
                    pmix_rank_info_t *rinfo;
                    bool proc_found = false;
                    PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {    
                        if (pset->members[n].rank == rinfo->pname.rank) {
                            proc_found = true; 
                            break;
                        }
                    }
                    if(!proc_found){
                        new_metric->local = false;
                        break;
                    }
                }
            }
            /* We couldnt find the PSet */
            if(!found){
                PMIX_ERROR_LOG(PMIX_ERR_BAD_PARAM);
                PMIX_RELEASE(new_metric);
                return;        
            }
        }else{
            nptr = NULL;
            PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
                if (0 == strcmp(new_metric->monitored_proc.nspace, ns->nspace)) {
                    nptr = ns;
                    break;
                }
            }
            /* We don't know about this nspace */
            if (NULL == nptr) {
                PMIX_RELEASE(new_metric);
                return;
            }
            if (0 == nptr->nlocalprocs) {
                new_metric->local = false;
            }else{
                /* TODO: Maybe later we can trade space for runtime by saving the local proc names in the tracker */
                pmix_rank_info_t *rinfo;
                bool proc_found = false;
                PMIX_LIST_FOREACH (rinfo, &nptr->ranks, pmix_rank_info_t) {    
                    if (new_metric->monitored_proc.rank == rinfo->pname.rank) {
                        proc_found = true; 
                        break;
                    }
                }
                if(!proc_found){
                    new_metric->local = false;
                }
            }
        }
    }

    /* Update involves remote processes: Ask the host envirnment for help */
    if(!new_metric->local && !(0 == strcmp(pmix_globals.myid.nspace, peer->info->pname.nspace) && pmix_globals.myid.rank == peer->info->pname.rank)){
        pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
            "[%s:%d] sensor:pset_monitor_start for requestor %s:%d - Asking host server for help",
            pmix_globals.myid.nspace, pmix_globals.myid.rank,
            peer->info->pname.nspace, peer->info->pname.rank);
        if(NULL == pmix_host_server.monitor){
            PMIX_RELEASE(new_metric);
            PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
            return;
        }
        pmix_info_t monitor;
        PMIX_INFO_CONSTRUCT(&monitor);
        PMIX_INFO_LOAD(&monitor, PMIX_SEND_PSET_MONITOR, NULL, PMIX_POINTER);
        if(PMIX_SUCCESS != (rc = pmix_host_server.monitor(&new_metric->provider, &monitor, PMIX_SUCCESS, info, ndirs, monitor_cbfunc, NULL))){
            PMIX_RELEASE(new_metric);
            PMIX_ERROR_LOG(rc);
            return;
        }
        return;
    }

    PMIX_INFO_FREE(info, ndirs);

    /* activate the event, triggering add_metric() asynchronously */
    pmix_event_assign(&new_metric->ev, pmix_psensor_base.evbase, -1, EV_WRITE, add_metric, new_metric);
    PMIX_POST_OBJECT(new_metric);
    pmix_event_active(&new_metric->ev, EV_WRITE, 1);
}

/* notify the requestor of a given tracker about a given metrics update */
void send_pset_monitor_metrics(pmix_pset_monitor_trkr_t *trk, pmix_pset_monitor_metric_t * metrics)
{
    pmix_status_t rc;
    pmix_info_caddy_t *ixfer;
    void *minfo;
    
    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:send_pset_monitor_metrics sending metrics of monitored proc %s:%d/ pset %s to requestor %s:%d, (%d infos)",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        metrics->monitored_proc.nspace, metrics->monitored_proc.rank, metrics->monitored_pset,
        trk->requestor->info->pname.nspace, trk->requestor->info->pname.rank, trk->ninfo);

    /* wrap targets in a pmix_data_array_t */
    pmix_proc_t source, *target;
    pmix_data_array_t darray;
    pmix_data_range_t range;

    /* The server is the soure of the notification. TODO: Need WILDCARD as a PRRTE daemon does not process events from itself */
    PMIX_PROC_CONSTRUCT(&source);
    PMIX_PROC_LOAD(&source, pmix_globals.myid.nspace, pmix_globals.myid.rank);

    PMIX_INFO_LIST_START(minfo);

    PMIX_INFO_LIST_ADD(rc, minfo, PMIX_MONITOR_ID, trk->id, PMIX_STRING);

    
    ///* The target of the notification is the requestor of the tracker (or PMIX_RANGE_RM if we are the requestor) */
    if(! (PMIX_CHECK_NSPACE(pmix_globals.myid.nspace, trk->requestor->info->pname.nspace) && PMIX_CHECK_RANK(pmix_globals.myid.rank, trk->requestor->info->pname.rank))){
        PMIX_DATA_ARRAY_CONSTRUCT(&darray, 1, PMIX_PROC);
        target = (pmix_proc_t *) darray.array;
        PMIX_LOAD_PROCID(&target[0], trk->requestor->info->pname.nspace, trk->requestor->info->pname.rank);
        PMIX_INFO_LIST_ADD(rc, minfo, PMIX_EVENT_CUSTOM_RANGE, &darray, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);

        range = PMIX_RANGE_CUSTOM;
    }else{
        range = PMIX_RANGE_RM;
    }

    if(NULL == metrics->monitored_pset){
        PMIX_INFO_LIST_ADD(rc, minfo, PMIX_MONITOR_PROC_NAME, &metrics->monitored_proc, PMIX_PROC);
    }else{
        PMIX_INFO_LIST_ADD(rc, minfo, PMIX_MONITOR_PSET_NAME, metrics->monitored_pset, PMIX_STRING);
    }
    if(NULL != metrics->counterlib_data){
        PMIX_INFO_LIST_ADD(rc, minfo, "counterlib_data", metrics->counterlib_data, PMIX_STRING);
    }

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:send_pset_monitor_metrics2 sending metrics of monitored proc %s:%d/ pset %s to requestor %s:%d, (%d infos)",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        metrics->monitored_proc.nspace, metrics->monitored_proc.rank, metrics->monitored_pset,
        trk->requestor->info->pname.nspace, trk->requestor->info->pname.rank, trk->ninfo);

    /* Pack all requested metrics */
    for(size_t i = 0; i < trk->ninfo; i++){

        pmix_output_verbose(40, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:send_metric add info %s",
        pmix_globals.myid.nspace, pmix_globals.myid.rank, trk->info[i].key);

        if(PMIX_CHECK_KEY(&trk->info[i], "ITERATION")){
            PMIX_INFO_LIST_ADD(rc, minfo, "ITERATION", &metrics->iteration, PMIX_INT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], "PMIX_CPU_CYCLES")){
            PMIX_INFO_LIST_ADD(rc, minfo, "PMIX_CPU_CYCLES", &metrics->cycles, PMIX_UINT64);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], "PMIX_INSTRUCTIONS")){
            PMIX_INFO_LIST_ADD(rc, minfo, "PMIX_INSTRUCTIONS", &metrics->instructions, PMIX_UINT64);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], "PMIX_CACHE_MISSES")){
            PMIX_INFO_LIST_ADD(rc, minfo, "PMIX_CACHE_MISSES", &metrics->cache_misses, PMIX_UINT64);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], "PMIX_BRANCH_MISSES")){
            PMIX_INFO_LIST_ADD(rc, minfo, "PMIX_BRANCH_MISSES", &metrics->branch_misses, PMIX_UINT64);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], "PMIX_TASK_CLOCK")){
            PMIX_INFO_LIST_ADD(rc, minfo, "PMIX_TASK_CLOCK", &metrics->task_clock, PMIX_UINT64);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], "PMIX_CPU_USAGE_PERCENT")){
            PMIX_INFO_LIST_ADD(rc, minfo, "PMIX_CPU_USAGE_PERCENT", &metrics->cpu_percent, PMIX_FLOAT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_OS_STATE)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_OS_STATE, &metrics->proc_stat.state, PMIX_STRING);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_TIME)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_TIME, &metrics->proc_stat.time, PMIX_UINT64);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_PERCENT_CPU)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_PERCENT_CPU, &metrics->proc_stat.percent_cpu, PMIX_FLOAT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_PRIORITY)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_PRIORITY, &metrics->proc_stat.priority, PMIX_INT32);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_NUM_THREADS)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_NUM_THREADS, &metrics->proc_stat.num_threads, PMIX_UINT16);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_PSS)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_PSS, &metrics->proc_stat.pss, PMIX_FLOAT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_VSIZE)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_VSIZE, &metrics->proc_stat.vsize, PMIX_FLOAT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_RSS)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_RSS, &metrics->proc_stat.rss, PMIX_FLOAT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_PEAK_VSIZE)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_PEAK_VSIZE, &metrics->proc_stat.peak_vsize, PMIX_FLOAT);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_CPU)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_CPU, &metrics->proc_stat.processor, PMIX_UINT16);
        }
        if(PMIX_CHECK_KEY(&trk->info[i], PMIX_PROC_SAMPLE_TIME)){
            PMIX_INFO_LIST_ADD(rc, minfo, PMIX_PROC_SAMPLE_TIME, &metrics->proc_stat.sample_time, PMIX_UINT64);
        }

    }

    ixfer = (pmix_info_caddy_t *) PMIX_NEW(pmix_info_caddy_t);

    /* convert the full list of job info into an array */
    PMIX_INFO_LIST_CONVERT(rc, minfo, &darray);
    PMIX_INFO_LIST_RELEASE(minfo);

    ixfer->info = (pmix_info_t *) darray.array;
    ixfer->ninfo = darray.size;
    
    //if(pmix_psensor_base_framework.framework_verbose > 9){
    //    pmix_output_verbose(9, pmix_psensor_base_framework.framework_output,
    //        "[%s:%d] sensor:send_pset_monitor_metrics print monitored proc %s:%d to requestor %s:%d",
    //        pmix_globals.myid.nspace, pmix_globals.myid.rank,
    //        metrics->monitored_proc.nspace, metrics->monitored_proc.rank,
    //        trk->requestor->info->pname.nspace, trk->requestor->info->pname.rank);
    //
    //
    //    print_info_elements(ixfer->info, ixfer->ninfo);
    //}

    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:send_pset_monitor_metrics sending notification of monitored proc %s:%d/ pset %s to requestor %s:%d range %s: %ld infos",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        metrics->monitored_proc.nspace, metrics->monitored_proc.rank, metrics->monitored_pset,
        trk->requestor->info->pname.nspace, trk->requestor->info->pname.rank, PMIx_Data_range_string(range), ixfer->ninfo);

    /* notify the clients */
    rc = PMIx_Notify_event(PMIX_MONITOR_PSET_ALERT, &source, range,
                            ixfer->info, ixfer->ninfo, opcbfunc, (void *) ixfer);
    if (PMIX_SUCCESS != rc) {
        PMIX_ERROR_LOG(rc);
    }
    pmix_output_verbose(1, pmix_psensor_base_framework.framework_output,
        "[%s:%d] sensor:send_pset_monitor_metrics sending metrics of monitored proc %s:%d/ pset %s to requestor %s:%d DONE",
        pmix_globals.myid.nspace, pmix_globals.myid.rank,
        metrics->monitored_proc.nspace, metrics->monitored_proc.rank, metrics->monitored_pset,
        trk->requestor->info->pname.nspace, trk->requestor->info->pname.rank);
}

/* requests a syscall for opening pset_monitor counters */
//static long perf_event_open(struct perf_event_attr *hw_event, pid_t pid,
//                int cpu, int group_fd, unsigned long flags)
//{
//    return syscall(__NR_perf_event_open, hw_event, pid, cpu, group_fd, flags);
//}

void print_info_elements(pmix_info_t *info, size_t ninfo)
{
    fprintf(stderr, "=== Print Info Element ===\n");

    for (size_t i = 0; i < ninfo; i++) {
        fprintf(stderr, "- Key: %s, ", info[i].key);

        /* now print the value depending on its type */
        switch (info[i].value.type) {
            case PMIX_UINT64:
                fprintf(stderr, "Value: %" PRIu64 "\n", info[i].value.data.uint64);
                break;
            case PMIX_UINT32:
                fprintf(stderr, "Value: %" PRIu32 "\n", info[i].value.data.uint32);
                break;
            case PMIX_INT:
                fprintf(stderr, "Value: %d\n", info[i].value.data.integer);
                break;
            case PMIX_STRING:
                fprintf(stderr, "Value: %s\n", (info[i].value.data.string != NULL) ? info[i].value.data.string : "NULL");
                break;
            default:
                fprintf(stderr, "Value: [unhandled type %d]\n", info[i].value.type);
                break;
        }
    }

    fprintf(stderr, "=== End of Print Info Element ===\n");
}