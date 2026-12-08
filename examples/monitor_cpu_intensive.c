#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <pmix.h>
#include <unistd.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <inttypes.h>
#include <math.h>
#include "examples.h"
#include <time.h>

pmix_proc_t proc;
char target_pset[256];

int intensive_work_duration = 1;


void* do_cpu_intensive_work(void* arg) {
    int duration_seconds = *((int*)arg);
    double result = 0.0;
    clock_t end_time = clock() + duration_seconds * CLOCKS_PER_SEC;
    while (clock() < end_time) {
        for (int i = 1; i < 1000; ++i) {
            result += sqrt((double)i);
        }
    }
    printf("CPU workload finished. Result: %f\n", result);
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
            case PMIX_PID:
                fprintf(stderr, "PID: %d\n", info[i].value.data.pid);
                break;
            case PMIX_STRING:
                fprintf(stderr, "Value: %s\n", info[i].value.data.string);
                break;
	    case PMIX_FLOAT:
                fprintf(stderr, "Value: %f\n", info[i].value.data.fval);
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

/* requests a syscall for opening perfevent counters */
static long perf_event_open(struct perf_event_attr *hw_event, pid_t pid,
                int cpu, int group_fd, unsigned long flags)
{
    return syscall(__NR_perf_event_open, hw_event, pid, cpu, group_fd, flags);
}
void calc_perfevent(pmix_info_t *info, unsigned int info_begin, int test_iteration);
/* collects predefined perf metrics and store them in a PMIx info array */
void calc_perfevent(pmix_info_t *info, unsigned int info_begin, int test_iteration)
{
    /* metric configs */
    #define N_EVENTS 5
    int configs[N_EVENTS] = {
        PERF_COUNT_HW_CPU_CYCLES,
        PERF_COUNT_HW_INSTRUCTIONS,
        PERF_COUNT_HW_CACHE_REFERENCES,   // we'll repurpose this
        PERF_COUNT_HW_CACHE_MISSES,
        PERF_COUNT_SW_TASK_CLOCK,
    };

    const char *keys[N_EVENTS] = {
        "PMIX_CPU_CYCLES",
        "PMIX_INSTRUCTIONS",
        "PMIX_CACHE_REFERENCES",          // will hold miss percent instead of raw refs
        "PMIX_CACHE_MISSES",
        "PMIX_TASK_CLOCK",
    };

    struct perf_event_attr attr;
    struct timespec ts_start, ts_end;
    uint64_t task_clock_ns = 0;
    uint64_t wall_ns = 0;
    uint64_t cache_ref = 0, cache_miss = 0;

    for (int i = 0; i < N_EVENTS; i++) {
        memset(&attr, 0, sizeof(attr));
        attr.size = sizeof(attr);
        attr.disabled = 1;
        attr.exclude_kernel = 1;
        attr.exclude_hv = 1;
        attr.inherit = 0;
        attr.type = (i == N_EVENTS-1) ? PERF_TYPE_SOFTWARE : PERF_TYPE_HARDWARE;
        attr.config = configs[i];

        int fd = perf_event_open(&attr, 0, -1, -1, 0);
        if (fd == -1) {
            perror("perf_event_open failed");
            continue;
        }

        clock_gettime(CLOCK_MONOTONIC, &ts_start);
        ioctl(fd, PERF_EVENT_IOC_RESET, 0);
        ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);

        if (test_iteration % 4 == 1) {
            do_cpu_intensive_work(&intensive_work_duration);
        }

        ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);
        clock_gettime(CLOCK_MONOTONIC, &ts_end);

        uint64_t value = 0;
        read(fd, &value, sizeof(uint64_t));
        close(fd);

        if (configs[i] == PERF_COUNT_SW_TASK_CLOCK) {
            task_clock_ns = value;
            wall_ns = (uint64_t)(ts_end.tv_sec - ts_start.tv_sec) * 1000000000ULL +
                      (uint64_t)(ts_end.tv_nsec - ts_start.tv_nsec);
        }
        if (configs[i] == PERF_COUNT_HW_CACHE_REFERENCES) cache_ref = value;
        if (configs[i] == PERF_COUNT_HW_CACHE_MISSES)     cache_miss = value;

        PMIX_INFO_LOAD(&info[info_begin + i], keys[i], &value, PMIX_UINT64);
    }

    /* overwrite PMIX_CACHE_REFERENCES with miss % instead of raw value */
    if (cache_ref > 0) {
        float miss_percent = ((double)cache_miss / (double)cache_ref) * 100.0;
        PMIX_INFO_LOAD(&info[info_begin + 2], "PMIX_CACHE_REFERENCES",
                       &miss_percent, PMIX_FLOAT);
    }

    /* CPU usage % */
    if (wall_ns > 0 && task_clock_ns > 0) {
        float cpu_percent = ((double)task_clock_ns / (double)wall_ns) * 100.0;
        PMIX_INFO_LOAD(&info[info_begin + N_EVENTS], "PMIX_CPU_USAGE_PERCENT",
                       &cpu_percent, PMIX_FLOAT);
    }
}

/* sends a perfevent monitor request to the server. The client initiates monitoring using PMIX_MONITOR_PSET_MONITOR.
 * Once accepted, it periodically sends its own metrics via PMIx_Notify_event.
 */
int main(int argc, char **argv)
{
    pmix_status_t rc;
    mylock_t mylock;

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

    if (proc.rank == 0) {
        pmix_proc_t target_proc;
        pmix_info_t *results;
        size_t nresults;
        PMIX_PROC_CONSTRUCT(&target_proc);
        strncpy(target_proc.nspace, proc.nspace, PMIX_MAX_NSLEN);
        target_proc.rank = 1;

        /* start a request to monitor rank 1 */
        pmix_info_t *monitor_target;
        PMIX_INFO_CREATE(monitor_target, 1);
        PMIX_INFO_LOAD(&monitor_target[0], PMIX_MONITOR_PSET, NULL, PMIX_POINTER);

        pmix_info_t *setup_info;
        PMIX_INFO_CREATE(setup_info, 8);
        PMIX_INFO_LOAD(&setup_info[0], PMIX_MONITOR_ID, "MONITOR_PSET_MONITOR", PMIX_STRING);
        int t = 1, d = 10;
        PMIX_INFO_LOAD(&setup_info[1], PMIX_MONITOR_UPDATE_INTERVAL, &t, PMIX_UINT32);
        PMIX_INFO_LOAD(&setup_info[2], PMIX_MONITOR_PSET_DROPS, &d, PMIX_UINT32);
        PMIX_INFO_LOAD(&setup_info[3], PMIX_MONITOR_PROC_NAME, &target_proc, PMIX_PROC);
        uint64_t dummy_cpu_cycles, dummy_inst, dummy_cache_misses = 0;
	float dummy_cpu_percent = 0.0f;
        PMIX_INFO_LOAD(&setup_info[4], "PMIX_CPU_CYCLES", &dummy_cpu_cycles, PMIX_UINT64);
        PMIX_INFO_LOAD(&setup_info[5], "PMIX_INSTRUCTIONS", &dummy_inst, PMIX_UINT64);
        PMIX_INFO_LOAD(&setup_info[6], "PMIX_CPU_USAGE_PERCENT", &dummy_cpu_percent, PMIX_FLOAT);
        PMIX_INFO_LOAD(&setup_info[7], "PMIX_CACHE_MISSES", &dummy_cache_misses, PMIX_UINT64);
	rc = PMIx_Process_monitor(monitor_target, PMIX_MONITOR_PSET_ALERT, setup_info, 8, &results, &nresults);
	PMIX_INFO_FREE(monitor_target, 1);
        //PMIX_INFO_FREE(results, nresults);
        fprintf(stderr, "request returned %d\n", rc);

        /* iteratively report metrics for the PSet */
        for (int iteration = 0; iteration < 20; iteration++) {
            PMIX_INFO_CREATE(monitor_target, 1);
            PMIX_INFO_LOAD(&monitor_target[0], PMIX_SEND_PSET_MONITOR, NULL, PMIX_POINTER);
            pmix_info_t *metrics;
            PMIX_INFO_CREATE(metrics, 9);
            pid_t pid = getpid();
            PMIX_INFO_LOAD(&metrics[0], "PID", &pid, PMIX_PID);
            PMIX_INFO_LOAD(&metrics[1], "ITERATION", &iteration, PMIX_INT);
            PMIX_INFO_LOAD(&metrics[2], PMIX_MONITOR_PSET_NAME, target_pset, PMIX_STRING);

            calc_perfevent(metrics, 3, iteration);

            fprintf(stderr, "Rank 0 send update \n");
            rc = PMIx_Process_monitor(monitor_target, PMIX_MONITOR_PSET_ALERT, metrics, 9, NULL, NULL);
            fprintf(stderr, "Rank 0 send update returned %d \n", rc);
            
            PMIX_INFO_FREE(metrics, 9);
            PMIX_INFO_FREE(monitor_target, 1);

            sleep(1);
        }
        PMIX_INFO_FREE(monitor_target, 1);
        PMIX_INFO_FREE(setup_info, 8);
    }

    /* if rank 1, request rank 0's metrics */
    if (proc.rank == 1) {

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
        PMIX_INFO_CREATE(observer_info, 8);
        PMIX_INFO_LOAD(&observer_info[0], PMIX_MONITOR_ID, "MONITOR_PSET_MONITOR", PMIX_STRING);
        int t = 1, d = 10;
        PMIX_INFO_LOAD(&observer_info[1], PMIX_MONITOR_UPDATE_INTERVAL, &t, PMIX_UINT32);
        PMIX_INFO_LOAD(&observer_info[2], PMIX_MONITOR_PSET_DROPS, &d, PMIX_UINT32);
        PMIX_INFO_LOAD(&observer_info[3], PMIX_MONITOR_PSET_NAME, target_pset, PMIX_STRING);
        uint64_t dummy_cpu_cycles, dummy_inst, dummy_cache_misses = 0;
        float dummy_cpu_percent = 0.0f;
        PMIX_INFO_LOAD(&observer_info[4], "PMIX_CPU_CYCLES", &dummy_cpu_cycles, PMIX_UINT64);
        PMIX_INFO_LOAD(&observer_info[5], "PMIX_INSTRUCTIONS", &dummy_inst, PMIX_UINT64);
        PMIX_INFO_LOAD(&observer_info[6], "PMIX_CPU_USAGE_PERCENT", &dummy_cpu_percent, PMIX_FLOAT);
        PMIX_INFO_LOAD(&observer_info[7], "PMIX_CACHE_MISSES", &dummy_cache_misses, PMIX_UINT64);
	rc = PMIx_Process_monitor(monitor_target, PMIX_MONITOR_PSET_ALERT, observer_info, 8, &results, &nresults);

        /* iteratively report updates about ourself */
        for (int iteration = 0; iteration < 20; iteration++) {
            PMIX_INFO_LOAD(&monitor_target[0], PMIX_SEND_PSET_MONITOR, NULL, PMIX_POINTER);
            pmix_info_t *metrics;
            PMIX_INFO_CREATE(metrics, 9);
            pid_t pid = getpid();
            PMIX_INFO_LOAD(&metrics[0], "PID", &pid, PMIX_PID);
            PMIX_INFO_LOAD(&metrics[1], "ITERATION", &iteration, PMIX_INT);
            PMIX_INFO_LOAD(&metrics[2], PMIX_MONITOR_PROC_NAME, &proc, PMIX_PROC);

            calc_perfevent(metrics, 3, iteration);

            rc = PMIx_Process_monitor(monitor_target, PMIX_MONITOR_PSET_ALERT, metrics, 9, &results, &nresults);
            PMIX_INFO_FREE(metrics, 9);

            sleep(1);
        }
        PMIX_INFO_FREE(monitor_target, 1);
        PMIX_INFO_FREE(observer_info, 8);
    }
    
    /* allow time to receive */
    sleep(1); //

    PMIx_Finalize(NULL, 0);
    fprintf(stderr, "Proc %d termintes\n", proc.rank);
    return 0;
}