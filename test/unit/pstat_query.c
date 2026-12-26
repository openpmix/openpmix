/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for the pstat framework's query contract - the entry point
 * every component implements (pmix_pstat.query).
 *
 * Everything a query is handed can have come off the wire. A client's
 * PMIx_Process_monitor request is unpacked by pmix_server_monitor() and
 * passed down without anything in between looking at it, and
 * PMIx_Check_key compares only the key - it says nothing about the type
 * the sender declared for the value. So a value typed as an integer was
 * being read as a pmix_data_array_t, and a PMIX_MONITOR_ID typed as an
 * integer was being handed to strdup: in both cases the union's bytes
 * become a pointer. The malformed cases below are those, and they fail
 * by crashing rather than by returning the wrong code.
 *
 * These assertions are framework contract, not component behavior, so
 * they hold for whichever component this host selects - plinux, pmacos,
 * pfreebsd or test. That is deliberate: the four implement query
 * separately, and a rule that only one of them honors is not a rule.
 *
 * This needs the MCA up but no server: pmix_init_util() establishes the
 * install dirs, the variable system and the component repository, and
 * only the per-process branch of query touches server state - which is
 * why every case here asks for node, disk or network statistics.
 */

#include "src/include/pmix_config.h"

#include "pmix_common.h"
#include "src/common/pmix_user_worker.h"
#include "src/include/pmix_globals.h"
#include "src/mca/base/pmix_base.h"
#include "src/mca/base/pmix_mca_base_framework.h"
#include "src/mca/pstat/base/base.h"
#include "src/runtime/pmix_init_util.h"
#include "src/runtime/pmix_progress_threads.h"
#include "src/server/pmix_server_ops.h"
#include "src/threads/pmix_threads.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        ++nfail;
    }
}

/* the value a malformed case declares as an integer; any component that
 * reads it as a pointer dies here rather than returning a status */
#define BOGUS_POINTER_BITS 42

/* true when every PMIX_DISK_RESOURCE_USAGE entry in the answer carries
 * the disk id that was asked for - vacuously true for an empty answer,
 * which is what a host that has no such device correctly returns */
static bool only_named_disk(const pmix_info_t *results, size_t nresults,
                            const char *wanted)
{
    const pmix_info_t *entry;
    size_t n, m, nentries;

    for (n = 0; n < nresults; n++) {
        if (!PMIx_Check_key(results[n].key, PMIX_DISK_RESOURCE_USAGE)) {
            continue;
        }
        if (PMIX_DATA_ARRAY != results[n].value.type ||
            NULL == results[n].value.data.darray) {
            return false;
        }
        entry = (const pmix_info_t *) results[n].value.data.darray->array;
        nentries = results[n].value.data.darray->size;
        for (m = 0; m < nentries; m++) {
            if (!PMIx_Check_key(entry[m].key, PMIX_DISK_ID)) {
                continue;
            }
            if (PMIX_STRING != entry[m].value.type ||
                NULL == entry[m].value.data.string ||
                0 != strcmp(entry[m].value.data.string, wanted)) {
                return false;
            }
        }
    }
    return true;
}

/* A query is made on the progress thread, and answered there once the
 * sample has been taken on another. Make one, and wait for its answer */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_proc_t *requestor;
    pmix_info_t *monitor;
    pmix_info_t *directives;
    size_t ndirs;
    pmix_status_t rc;
    pmix_info_t *results;
    size_t nresults;
} ask_t;

static void answered(pmix_status_t status, pmix_info_t *results, size_t nresults, void *cbdata)
{
    ask_t *a = (ask_t *) cbdata;

    a->rc = status;
    a->results = results;
    a->nresults = nresults;
    PMIX_WAKEUP_THREAD(&a->lock);
}

static void do_ask(int sd, short args, void *cbdata)
{
    ask_t *a = (ask_t *) cbdata;
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    rc = pmix_pstat.query(a->requestor, a->monitor, PMIX_SUCCESS, a->directives, a->ndirs,
                          answered, a);
    if (PMIX_SUCCESS != rc) {
        /* there will be no answer */
        answered((PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc, NULL, 0, a);
    }
}

static pmix_status_t ask(pmix_proc_t *requestor, pmix_info_t *monitor, pmix_status_t error,
                         pmix_info_t *directives, size_t ndirs, pmix_info_t **results,
                         size_t *nresults)
{
    ask_t a;
    PMIX_HIDE_UNUSED_PARAMS(error);

    memset(&a, 0, sizeof(a));
    PMIX_CONSTRUCT_LOCK(&a.lock);
    a.requestor = requestor;
    a.monitor = monitor;
    a.directives = directives;
    a.ndirs = ndirs;
    PMIX_THREADSHIFT(&a, do_ask);
    PMIX_WAIT_THREAD(&a.lock);
    PMIX_DESTRUCT_LOCK(&a.lock);
    *results = a.results;
    *nresults = a.nresults;
    return a.rc;
}

int main(int argc, char **argv)
{
    pmix_proc_t requestor;
    pmix_info_t monitor, directive;
    pmix_info_t *results, *fptr;
    pmix_data_array_t fields;
    size_t nresults;
    pmix_status_t rc;
    int ret;

    (void) argc;
    (void) argv;

    /* keep the caller's own MCA parameter files out of the results, as
     * the mca/ suite does */
    setenv("PMIX_MCA_mca_base_param_files", "none", 1);

    pmix_event_use_threads();
    ret = pmix_init_util(NULL, 0, NULL);
    if (PMIX_SUCCESS != ret) {
        fprintf(stderr, "pmix_init_util failed: %d\n", ret);
        return 1;
    }
    pmix_globals.evbase = pmix_progress_thread_init(NULL);
    if (NULL == pmix_globals.evbase || PMIX_SUCCESS != pmix_progress_thread_start(NULL)) {
        fprintf(stderr, "the progress thread did not start\n");
        return 1;
    }
    PMIX_CONSTRUCT(&pmix_server_globals.clients, pmix_pointer_array_t);
    ret = pmix_mca_base_framework_open(&pmix_pstat_base_framework, PMIX_MCA_BASE_OPEN_DEFAULT);
    if (PMIX_SUCCESS != ret) {
        fprintf(stderr, "pstat framework failed to open: %d\n", ret);
        return 1;
    }
    ret = pmix_pstat_base_select();
    if (PMIX_SUCCESS != ret) {
        fprintf(stderr, "pstat selection failed: %d\n", ret);
        return 1;
    }
    fprintf(stdout, "\npstat component in use: %s\n\n",
            (NULL == pmix_pstat_base_component) ? "none (unsupported stubs)"
                                                : pmix_pstat_base_component->pmix_mca_component_name);

    PMIx_Load_procid(&requestor, "pstat.query.test", 0);

    /* ------------------------------------------------------------------
     * A cancel names the monitor to stop in the monitor's own value, so
     * that value has to actually be a string.
     */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_CANCEL);
    monitor.value.type = PMIX_SIZE;
    monitor.value.data.size = BOGUS_POINTER_BITS;
    results = NULL;
    nresults = 0;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("cancel: a non-string id is rejected", PMIX_ERR_BAD_PARAM == rc);
    PMIX_INFO_DESTRUCT(&monitor);

    /* A string that is NULL names no monitor in particular: it cancels
     * every one the caller started, and there are none yet */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_CANCEL);
    monitor.value.type = PMIX_STRING;
    monitor.value.data.string = NULL;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("cancel: a NULL id is not an error", PMIX_SUCCESS == rc);
    PMIX_INFO_DESTRUCT(&monitor);

    /* Cancelling something that is not running is deliberately not an
     * error - the caller cannot know whether its monitor already ended.
     * With nothing on the ops list this also covers the empty-list
     * shortcut; with an op on it that carries no id (a rate given
     * without a PMIX_MONITOR_ID is legal) it covers the walk that must
     * not hand strcmp a NULL. */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_CANCEL);
    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_CANCEL, "no.such.monitor", PMIX_STRING);
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("cancel: an unknown id is not an error", PMIX_SUCCESS == rc);
    PMIX_INFO_DESTRUCT(&monitor);

    /* ------------------------------------------------------------------
     * Only the process that started a monitor may cancel it - not
     * another process, nor another rank of the same job. The op is
     * planted directly, as a periodic monitor leaves it, so that no timer
     * is involved.
     */
    {
        pmix_pstat_op_t *op;
        pmix_proc_t other;
        bool present;

        op = PMIX_NEW(pmix_pstat_op_t);
        PMIx_Load_procid(&op->requestor, requestor.nspace, requestor.rank);
        op->id = strdup("mine");
        op->rate = 5;
        pmix_list_append(&pmix_pstat_base.ops, &op->super);

        PMIx_Load_procid(&other, "pstat.query.other", 0);
        PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_CANCEL, "mine", PMIX_STRING);
        rc = ask(&other, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
        present = (1 == pmix_list_get_size(&pmix_pstat_base.ops));
        report("cancel: another process cannot cancel a monitor it did not start",
               PMIX_SUCCESS == rc && present);

        /* same nspace, different rank: still somebody else */
        PMIx_Load_procid(&other, requestor.nspace, requestor.rank + 1);
        rc = ask(&other, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
        present = (1 == pmix_list_get_size(&pmix_pstat_base.ops));
        report("cancel: another rank of the same job cannot cancel it either",
               PMIX_SUCCESS == rc && present);

        rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
        present = (0 < pmix_list_get_size(&pmix_pstat_base.ops));
        report("cancel: the process that started it can", PMIX_SUCCESS == rc && !present);
        PMIX_INFO_DESTRUCT(&monitor);
        if (present) {
            /* leave the list as the rest of the test expects it */
            op = (pmix_pstat_op_t *) pmix_list_remove_first(&pmix_pstat_base.ops);
            PMIX_RELEASE(op);
        }
    }

    /* ------------------------------------------------------------------
     * A cancel with no id ends every monitor its caller started, including
     * one that was given no id of its own - and nobody else's.
     */
    {
        pmix_pstat_op_t *op, *left;
        const char *ids[] = {"first", NULL, "second"};
        pmix_proc_t other;
        int n;

        PMIx_Load_procid(&other, requestor.nspace, requestor.rank + 1);
        for (n = 0; n < 6; n++) {
            op = PMIX_NEW(pmix_pstat_op_t);
            /* theirs lie between and after the caller's */
            op->requestor = (0 == n % 2) ? requestor : other;
            if (NULL != ids[n / 2]) {
                op->id = strdup(ids[n / 2]);
            }
            op->rate = 5;
            pmix_list_append(&pmix_pstat_base.ops, &op->super);
        }
        PMIX_INFO_CONSTRUCT(&monitor);
        PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_CANCEL);
        monitor.value.type = PMIX_STRING;
        monitor.value.data.string = NULL;
        rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
        PMIX_INFO_DESTRUCT(&monitor);

        n = 0;
        PMIX_LIST_FOREACH (left, &pmix_pstat_base.ops, pmix_pstat_op_t) {
            if (left->requestor.rank == requestor.rank) {
                ++n;
            }
        }
        report("cancel: a NULL id ends every monitor the caller started",
               PMIX_SUCCESS == rc && 0 == n);
        report("cancel: a NULL id leaves the monitors of others alone",
               3 == (int) pmix_list_get_size(&pmix_pstat_base.ops) - n);
        while (NULL != (op = (pmix_pstat_op_t *) pmix_list_remove_first(&pmix_pstat_base.ops))) {
            PMIX_RELEASE(op);
        }
    }

    /* ------------------------------------------------------------------
     * The monitor's value carries the list of fields being asked for as
     * a data array. Anything else is malformed - and must not be read as
     * one.
     */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NET_RESOURCE_USAGE);
    monitor.value.type = PMIX_SIZE;
    monitor.value.data.size = BOGUS_POINTER_BITS;
    results = NULL;
    nresults = 0;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("fields: a non-array monitor value is rejected", PMIX_ERR_BAD_PARAM == rc);
    report("fields: a rejected request returns no results",
           NULL == results && 0 == nresults);
    PMIX_INFO_DESTRUCT(&monitor);

    /* An absent value is not malformed: it is how a caller asks for
     * every field in the category. */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NET_RESOURCE_USAGE);
    monitor.value.type = PMIX_UNDEF;
    results = NULL;
    nresults = 0;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("fields: an undefined monitor value means every field", PMIX_SUCCESS == rc);
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_INFO_DESTRUCT(&monitor);

    /* So does an empty array, whatever element type it declares - it has
     * no elements to read, and callers ask for "everything" that way */
    {
        pmix_data_array_t empty = {.type = PMIX_PROC, .size = 0, .array = NULL};

        PMIX_INFO_CONSTRUCT(&monitor);
        PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NET_RESOURCE_USAGE);
        monitor.value.type = PMIX_DATA_ARRAY;
        monitor.value.data.darray = &empty;
        results = NULL;
        nresults = 0;
        rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
        report("fields: an empty array of any type means every field", PMIX_SUCCESS == rc);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
        /* the array is ours, not the info's */
        monitor.value.type = PMIX_UNDEF;
    }

    /* ------------------------------------------------------------------
     * The monitor fields and the target procs must be data arrays of
     * the expected datatype. The payload is a pair of well-formed
     * pmix_info_t labeled with another datatype.
     */
    {
        pmix_info_t real[2];
        pmix_data_array_t mislabeled;

        PMIX_INFO_LOAD(&real[0], PMIX_DISK_ID, "sd01", PMIX_STRING);
        PMIX_INFO_LOAD(&real[1], PMIX_DISK_READ_COMPLETED, NULL, PMIX_BOOL);
        mislabeled.type = PMIX_UINT8;
        mislabeled.size = 2;
        mislabeled.array = real;
        PMIX_INFO_CONSTRUCT(&monitor);
        PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_DISK_RESOURCE_USAGE);
        monitor.value.type = PMIX_DATA_ARRAY;
        monitor.value.data.darray = &mislabeled;
        results = NULL;
        nresults = 0;
        rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
        report("fields: an array that is not of pmix_info_t is rejected",
               PMIX_ERR_BAD_PARAM == rc);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
        /* the array is ours, not the info's - do not destruct through it */
        monitor.value.type = PMIX_UNDEF;

        /* and the same for the procs a request targets */
        PMIX_INFO_CONSTRUCT(&monitor);
        PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_PROC_RESOURCE_USAGE);
        monitor.value.type = PMIX_UNDEF;
        PMIX_INFO_CONSTRUCT(&directive);
        PMIX_LOAD_KEY(directive.key, PMIX_MONITOR_TARGET_PROCS);
        directive.value.type = PMIX_DATA_ARRAY;
        directive.value.data.darray = &mislabeled;
        results = NULL;
        nresults = 0;
        rc = ask(&requestor, &monitor, PMIX_SUCCESS, &directive, 1, &results,
                              &nresults);
        report("targets: a proc list that is not of pmix_proc_t is rejected",
               PMIX_ERR_BAD_PARAM == rc);
        if (NULL != results) {
            PMIX_INFO_FREE(results, nresults);
        }
        directive.value.type = PMIX_UNDEF;

        PMIX_INFO_DESTRUCT(&real[0]);
        PMIX_INFO_DESTRUCT(&real[1]);
    }

    /* ------------------------------------------------------------------
     * PMIX_MONITOR_ID is the caller's handle for the monitor. It is
     * strdup'ed, so it too has to really be a string.
     */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_LOAD_KEY(monitor.key, PMIX_MONITOR_NET_RESOURCE_USAGE);
    monitor.value.type = PMIX_UNDEF;
    PMIX_INFO_CONSTRUCT(&directive);
    PMIX_LOAD_KEY(directive.key, PMIX_MONITOR_ID);
    directive.value.type = PMIX_SIZE;
    directive.value.data.size = BOGUS_POINTER_BITS;
    results = NULL;
    nresults = 0;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, &directive, 1, &results, &nresults);
    report("directives: a non-string monitor id is rejected", PMIX_ERR_BAD_PARAM == rc);
    PMIX_INFO_DESTRUCT(&directive);
    PMIX_INFO_DESTRUCT(&monitor);

    /* ------------------------------------------------------------------
     * Naming a device restricts the answer to that device. Which
     * devices a host actually has is not knowable here, so the
     * assertion is the one that holds everywhere: nothing that was not
     * asked for comes back. On a host with no "sd01" that is an empty
     * answer, which is still the right answer - and it is not what the
     * canned component used to give, because it ignored the filter and
     * reported both of its fabricated disks.
     */
    PMIX_DATA_ARRAY_CONSTRUCT(&fields, 2, PMIX_INFO);
    fptr = (pmix_info_t *) fields.array;
    PMIX_INFO_LOAD(&fptr[0], PMIX_DISK_ID, "sd01", PMIX_STRING);
    PMIX_INFO_LOAD(&fptr[1], PMIX_DISK_READ_COMPLETED, NULL, PMIX_BOOL);
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_INFO_LOAD(&monitor, PMIX_MONITOR_DISK_RESOURCE_USAGE, &fields, PMIX_DATA_ARRAY);
    PMIX_DATA_ARRAY_DESTRUCT(&fields);
    results = NULL;
    nresults = 0;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("filter: a disk request naming a device is accepted", PMIX_SUCCESS == rc);
    report("filter: no device other than the one named is reported",
           PMIX_SUCCESS != rc || only_named_disk(results, nresults, "sd01"));
    if (NULL != results) {
        PMIX_INFO_FREE(results, nresults);
    }
    PMIX_INFO_DESTRUCT(&monitor);

    /* ------------------------------------------------------------------
     * A monitor key naming statistics this framework does not collect
     * has to say so, rather than reporting a success it did nothing for
     * - the caller falls back to the host environment on that answer.
     */
    PMIX_INFO_CONSTRUCT(&monitor);
    PMIX_INFO_LOAD(&monitor, PMIX_JOB_SIZE, NULL, PMIX_BOOL);
    results = NULL;
    nresults = 0;
    rc = ask(&requestor, &monitor, PMIX_SUCCESS, NULL, 0, &results, &nresults);
    report("dispatch: an unrecognized monitor key is not supported",
           PMIX_ERR_NOT_SUPPORTED == rc);
    PMIX_INFO_DESTRUCT(&monitor);

    (void) pmix_progress_thread_pause(NULL);
    pmix_user_worker_finalize();
    (void) pmix_mca_base_framework_close(&pmix_pstat_base_framework);
    (void) pmix_progress_thread_stop(NULL);
    pmix_globals.evbase = NULL;

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    return (nfail > 0) ? 1 : 0;
}
