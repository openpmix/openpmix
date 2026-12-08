#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <pmix.h>
#include <unistd.h>
#include <inttypes.h>
#include <math.h>
#include "examples.h"

pmix_proc_t proc;
char target_pset[256];
char *buffer;

void* do_memory_intensive_work(int test_iteration) {
    size_t buffer_size = 128 * 1024 * 1024; // 128 MB
    buffer = malloc(buffer_size);
    if (!buffer) {
        perror("Memory allocation failed");
        return NULL;
    }

    printf("Client [%s:%d] started. Memory workload started for. Iteration: [%d]. Allocated %zu MB\n", proc.nspace, proc.rank, test_iteration, buffer_size / (1024 * 1024));

    for (size_t i = 0; i < buffer_size; i += 4096) {
        buffer[i]++;  // Touch every page
    }

    printf("Memory workload finished\n");
    return NULL;
}

/* query callback function */
static void query_cbfunc(pmix_status_t status,
                         pmix_info_t *info, size_t ninfo,
                         void *cbdata,
                         pmix_release_cbfunc_t relcbfunc, void *relcbdata)
{
    mylock_t *lock = (mylock_t *)cbdata;
    char **argv = NULL;
    if (PMIX_SUCCESS == status) {
        for (size_t i = 0; i < ninfo; ++i) {
            printf(">>> Query callback received %s:\n", info[i].key);
            if (0 == strcmp(info[i].key, PMIX_QUERY_RESULTS)) {
                pmix_data_array_t *darray = info[i].value.data.darray;
                pmix_info_t *v = (pmix_info_t *)darray->array;
                for (size_t j = 0; j < darray->size; ++j) {
                    if(PMIX_CHECK_KEY(&v[j], PMIX_QUERY_PSET_NAMES)){
                        printf("Found pset: %s:%s\n", v[j].key, v[j].value.data.string);
                        argv = pmix_argv_split_with_empty(v[j].value.data.string, ',');
                        strcpy(target_pset, argv[1]);
                        pmix_argv_free(argv);
                    }

                }
            }
        }
    } else {
        fprintf(stderr, "Query failed with status: %s\n", PMIx_Error_string(status));
    }

    if (NULL != relcbfunc) {
        relcbfunc(relcbdata);
    }

    DEBUG_WAKEUP_THREAD(lock);
}

/* this is the event notification function we pass down below
 * when registering for general events - i.e.,, the default
 * handler. We don't technically need to register one, but it
 * is usually good practice to catch any events that occur */
static void notification_fn(size_t evhdlr_registration_id, pmix_status_t status,
                            const pmix_proc_t *source, pmix_info_t info[], size_t ninfo,
                            pmix_info_t results[], size_t nresults,
                            pmix_event_notification_cbfunc_fn_t cbfunc, void *cbdata)
{
    (void)status;
    (void)evhdlr_registration_id;
    (void)source;
    (void)results;
    (void)nresults;
    
    fprintf(stderr, "notification_fn() | ndir: %ld, proc namespace: %s, proc rank: %d, pid: %d\n", ninfo, proc.nspace, proc.rank, getpid());
    fflush(NULL);
    /* print received metrics */
    for (size_t i = 0; i < ninfo; i++) {
        fprintf(stderr, "Key: %s - ", info[i].key);
        switch (info[i].value.type) {
            case PMIX_INT:
                fprintf(stderr, "Value (int): %d\n", info[i].value.data.integer);
                break;
            case PMIX_UINT64:
                fprintf(stderr, "Value: %" PRIu64 "\n", info[i].value.data.uint64);
                break;
            case PMIX_UINT16:
                fprintf(stderr, "Value: %" PRIu16 "\n", info[i].value.data.uint16);
                break;
            case PMIX_UINT32:
                fprintf(stderr, "Value: %" PRIu32 "\n", info[i].value.data.uint32);
                break;
            case PMIX_FLOAT:
                fprintf(stderr, "Value: %f \n", info[i].value.data.fval);
                break;
            case PMIX_PID:
                fprintf(stderr, "PID: %d\n", info[i].value.data.pid);
                break;
            case PMIX_STRING:
                fprintf(stderr, "Value: %s\n", info[i].value.data.string);
                break;
            default:
                fprintf(stderr, "Value (unknown type)\n");
                break;
        }
    }           

    /* call cbfunc to tell PMIx we are done */
    if (NULL != cbfunc) {
        cbfunc(PMIX_EVENT_ACTION_COMPLETE, NULL, 0, NULL, NULL, cbdata);
    }
}

/* registration callback */
static void evhandler_reg_callbk(pmix_status_t status, size_t evhandler_ref, void *cbdata)
{
    mylock_t *lock = (mylock_t *) cbdata;
    if (PMIX_SUCCESS != status) {
        fprintf(stderr, "Client %s:%d EVENT HANDLER REGISTRATION FAILED WITH STATUS %d, ref=%lu\n",
                proc.nspace, proc.rank, status, (unsigned long) evhandler_ref);
    }
    lock->status = status;
    lock->evhandler_ref = evhandler_ref;
    DEBUG_WAKEUP_THREAD(lock);
}


/* sends a pset monitor request to the server. The client initiates monitoring using PMIX_MONITOR_PSET.
 * Once accepted, it periodically sends its own metrics via PMIx_Notify_event.
 */
int main(int argc, char **argv)
{
    pmix_status_t rc;
    mylock_t mylock;
    char monitor_id[256];
    (void)argc;
    (void)argv;

    rc = PMIx_Init(&proc, NULL, 0);
    if (rc != PMIX_SUCCESS) {
        fprintf(stderr, "PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    printf("Started [%s:%d]\n", proc.nspace, proc.rank);

    /* query pset name */
    pmix_query_t query;
    PMIX_QUERY_CONSTRUCT(&query);
    PMIX_ARGV_APPEND(rc, query.keys, PMIX_QUERY_NUM_PSETS);
    PMIX_ARGV_APPEND(rc, query.keys, PMIX_QUERY_PSET_NAMES);
    DEBUG_CONSTRUCT_LOCK(&mylock);
    if (PMIX_SUCCESS != (rc = PMIx_Query_info_nb(&query, 1, query_cbfunc, (void *)&mylock))) {
        fprintf(stderr, "PMIx_Query_info failed: %d\n", rc);
    }
    DEBUG_WAIT_THREAD(&mylock);
    DEBUG_DESTRUCT_LOCK(&mylock);

    

    /* register event callback functions */
    DEBUG_CONSTRUCT_LOCK(&mylock);
    pmix_status_t event_code = PMIX_MONITOR_PSET_ALERT;
    PMIx_Register_event_handler(&event_code, 1,
                                 NULL, 0,
                                 notification_fn,
                                 evhandler_reg_callbk,
                                 (void *) &mylock);
    /* wait for registration to complete */
    DEBUG_WAIT_THREAD(&mylock);
    rc = mylock.status;
    DEBUG_DESTRUCT_LOCK(&mylock);

    pmix_proc_t target_proc;
    pmix_info_t *results;
    size_t nresults;

    PMIX_PROC_CONSTRUCT(&target_proc);
    strncpy(target_proc.nspace, proc.nspace, PMIX_MAX_NSLEN);
    target_proc.rank = 0;
    
    /* start a request for the PSet */
    pmix_info_t *monitor_target;
    PMIX_INFO_CREATE(monitor_target, 1);
    PMIX_INFO_LOAD(&monitor_target[0], PMIX_MONITOR_PSET, NULL, PMIX_POINTER);
    pmix_info_t *observer_info;
    PMIX_INFO_CREATE(observer_info, 9);
    snprintf(monitor_id, 255, "MONITOR_SAMPLING_REQ:%d", proc.rank);
    PMIX_INFO_LOAD(&observer_info[0], PMIX_MONITOR_ID, monitor_id, PMIX_STRING);
    int t = 1, d = 10;
    PMIX_INFO_LOAD(&observer_info[1], PMIX_MONITOR_UPDATE_INTERVAL, &t, PMIX_UINT32);
    PMIX_INFO_LOAD(&observer_info[2], PMIX_MONITOR_PSET_DROPS, &d, PMIX_UINT32);
    PMIX_INFO_LOAD(&observer_info[3], PMIX_MONITOR_PSET_NAME, target_pset, PMIX_STRING);

    uint64_t dummy_rss, dummy_pvsize, dummy_vsize, dummy_pss = 0;
    PMIX_INFO_LOAD(&observer_info[4], PMIX_PROC_RSS, &dummy_rss, PMIX_UINT64);
    PMIX_INFO_LOAD(&observer_info[5], PMIX_PROC_PEAK_VSIZE, &dummy_pvsize, PMIX_UINT64);
    PMIX_INFO_LOAD(&observer_info[6], PMIX_PROC_VSIZE, &dummy_vsize, PMIX_UINT64);
    PMIX_INFO_LOAD(&observer_info[7], PMIX_PROC_PSS, &dummy_pss, PMIX_UINT64);

    PMIX_INFO_LOAD(&observer_info[8], PMIX_MONITOR_SAMPLE_INTERVAL, &t, PMIX_UINT32);
    rc = PMIx_Process_monitor(monitor_target, PMIX_MONITOR_PSET_ALERT, observer_info,9, &results, &nresults);

    PMIX_INFO_FREE(monitor_target, 1);
    PMIX_INFO_FREE(observer_info, 9);
    // Run Memory-heavy workload
    for (int i = 0; i < 20; ++i) {
        if (i % 4 == 1) {
            do_memory_intensive_work(i);
        }
        // Allocate the memory for 1 iteration
        else if (i % 4 == 2) {
            free(buffer);
        }
        sleep(1);
    }


    PMIx_Finalize(NULL, 0);
    fprintf(stderr, "Proc %d termintes sampling\n", proc.rank);
    return 0;
}