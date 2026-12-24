/*
 * Copyright (c) 2004-2008 The Trustees of Indiana University and Indiana
 *                         University Research and Technology
 *                         Corporation.  All rights reserved.
 * Copyright (c) 2004-2005 The University of Tennessee and The University
 *                         of Tennessee Research Foundation.  All rights
 *                         reserved.
 * Copyright (c) 2004-2005 High Performance Computing Center Stuttgart,
 *                         University of Stuttgart.  All rights reserved.
 * Copyright (c) 2004-2005 The Regents of the University of California.
 *                         All rights reserved.
 * Copyright (c) 2007-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2008      Sun Microsystems, Inc.  All rights reserved.
 *
 * Copyright (c) 2019      Intel, Inc.  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "pmix_config.h"
#include "pmix_common.h"

#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <string.h>
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include "src/include/pmix_globals.h"
#include "src/mca/pstat/base/base.h"
#include "src/mca/pstat/pstat.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_printf.h"

#include "pstat_test.h"

/*
 * API functions
 */
static pmix_status_t module_init(void);
static pmix_status_t query(pmix_proc_t *requestor,
                           const pmix_info_t *monitor, pmix_status_t error,
                           const pmix_info_t directives[], size_t ndirs,
                           pmix_pstat_base_cbfunc_t cbfunc, void *cbdata);
static pmix_status_t module_fini(void);

/*
 * The canned-data pstat module
 */
const pmix_pstat_base_module_t pmix_pstat_test_module = {
    /* Initialization function */
    .init = module_init,
    .query = query,
    .finalize = module_fini
};

/* What the base's query calls to read each kind of statistics. They run on
 * a thread of the requester's user - see pmix_pstat_base_readers_t */
static pmix_status_t proc_stat(void *answer, pmix_pstat_op_t *op,
                               const pmix_pstat_target_t *tgt, pid_t pid);
static pmix_status_t node_stat(void *answer, pmix_ndstats_t *ndst);
static pmix_status_t net_stat(void *answer, char **nets, pmix_netstats_t *netst);
static pmix_status_t disk_stat(void *answer, char **disks, pmix_dkstats_t *dkst);

static const pmix_pstat_base_readers_t readers = {
    .proc = proc_stat,
    .node = node_stat,
    .net = net_stat,
    .disk = disk_stat
};

static pmix_status_t query(pmix_proc_t *requestor,
                           const pmix_info_t *monitor, pmix_status_t error,
                           const pmix_info_t directives[], size_t ndirs,
                           pmix_pstat_base_cbfunc_t cbfunc, void *cbdata)
{
    return pmix_pstat_base_query(&readers, requestor, monitor, error, directives, ndirs,
                                 cbfunc, cbdata);
}


static pmix_status_t module_init(void)
{
    return PMIX_SUCCESS;
}

static pmix_status_t module_fini(void)
{
    return PMIX_SUCCESS;
}


/* Fabricated statistics - nothing is read, so there is no owner to check */
static pmix_status_t proc_stat(void *answer, pmix_pstat_op_t *op,
                               const pmix_pstat_target_t *tgt, pid_t pid)
{
    pmix_procstats_t *pst = &op->pstats;
    pmix_proc_t proc;
    pmix_status_t rc;
    char state[2];
    int32_t i32;
    float fval;
    uint16_t u16;
    void *cache;
    time_t sample_time;
    struct timeval evtime;
    pmix_data_array_t darray;

    time(&sample_time);
    cache = PMIx_Info_list_start();

    // start with the proc ID, for a PMIx process
    if (tgt->named) {
        PMIx_Load_procid(&proc, tgt->name.nspace, tgt->name.rank);
        rc = PMIx_Info_list_add(cache, PMIX_PROCID, &proc, PMIX_PROC);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    // add the pid
    rc = PMIx_Info_list_add(cache, PMIX_PROC_PID, &pid, PMIX_PID);
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_list_release(cache);
        return rc;
    }
    // add the hostname
    rc = PMIx_Info_list_add(cache, PMIX_HOSTNAME, op->hostname, PMIX_STRING);
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_list_release(cache);
        return rc;
    }

    /* save the cmd name */
    if (pst->cmdline) {
        rc = PMIx_Info_list_add(cache, PMIX_CMD_LINE, "test-stats", PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    state[0] = 'R';
    state[1] = '\0';
    if (pst->state) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_OS_STATE, state, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    evtime.tv_sec = 1234;
    evtime.tv_usec = 5678;
    if (pst->time) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_TIME, (void*)&evtime, PMIX_TIMEVAL);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    /* save the priority */
    if (pst->pri) {
        i32 = 5;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_PRIORITY, &i32, PMIX_INT32);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    /* get number of threads */
    if (pst->nthreads) {
        u16 = 10;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_NUM_THREADS, &u16, PMIX_UINT16);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    /* finally - get the processor */
    if (pst->cpu) {
        u16 = 2;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_CPU, &u16, PMIX_UINT16);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    if (pst->pkvsize) {
        fval = 1.38;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_PEAK_VSIZE, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    if (pst->vsize) {
        fval = 7.92;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_VSIZE, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    if (pst->rss) {
        fval = 3.01;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_RSS, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    if (pst->pss) {
        fval = 0.32;
        rc = PMIx_Info_list_add(cache, PMIX_PROC_PSS, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }

    // record the sample time
    rc = PMIx_Info_list_add(cache, PMIX_PROC_SAMPLE_TIME, &sample_time, PMIX_TIME);
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_list_release(cache);
        return rc;
    }
    // add this to the final answer
    rc = PMIx_Info_list_convert(cache, &darray);
    PMIx_Info_list_release(cache);
    if (PMIX_SUCCESS != rc) {
        /* the conversion creates its array before filling it, so a failure
         * partway still leaves one here to release */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        return rc;
    }
    rc = PMIx_Info_list_add(answer, PMIX_PROC_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
    /* the add deep-copies the array into the list, so this one is still
     * ours - keeping it leaks a full sample for every process on every
     * tick of a periodic monitor */
    PMIX_DATA_ARRAY_DESTRUCT(&darray);

    return rc;
}

static pmix_status_t disk_stat(void *answer,
                               char **disks,
                               pmix_dkstats_t *dkst)
{
    char *dptr;
    void *cache;
    int n;
    bool takeit;
    uint64_t u64;
    pmix_data_array_t darray;
    time_t sample_time;
    pmix_status_t rc;

    time(&sample_time);

    for (n=0; n < 2; n++) {
        pmix_asprintf(&dptr, "sd%02d", n);
        /* a NULL list means every device; otherwise report only the
         * ones named, the same way the real readers do - a caller that
         * forces this component must get the answer it asked for and
         * not one device more */
        if (NULL == disks) {
            takeit = true;
        } else {
            takeit = (0 <= PMIx_Argv_idx(disks, dptr));
        }
        if (!takeit) {
            free(dptr);
            continue;
        }
        /* take the fields of interest */
        cache = PMIx_Info_list_start();
        // start with the diskID
        rc = PMIx_Info_list_add(cache, PMIX_DISK_ID, dptr, PMIX_STRING);
        free(dptr);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
        if (dkst->rdcompleted) {
            u64 = 123456;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_COMPLETED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->rdmerged) {
            u64 = 789;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_MERGED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->rdsectors) {
            u64 = 123;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_SECTORS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->rdms) {
            u64 = 1902;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_MILLISEC, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }

        if (dkst->wrtcompleted) {
            u64 = 12334;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_COMPLETED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->wrtmerged) {
            u64 = 5678;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_MERGED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->wrtsectors) {
            u64 = 9032;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_SECTORS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->wrtms) {
            u64 = 89324;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_MILLISEC, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }

        if (dkst->ioprog) {
            u64 = 123;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_IO_IN_PROGRESS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->ioms) {
            u64 = 2343545546;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_IO_MILLISEC, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (dkst->ioweight) {
            u64 = 3452;
            rc = PMIx_Info_list_add(cache, PMIX_DISK_IO_WEIGHTED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }

        // record the sample time
        rc = PMIx_Info_list_add(cache, PMIX_DISK_SAMPLE_TIME, &sample_time, PMIX_TIME);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }

        // add this to the final answer
        rc = PMIx_Info_list_convert(cache, &darray);
        PMIx_Info_list_release(cache);
        if (PMIX_SUCCESS != rc) {
            /* the conversion creates its array before filling it, so a
             * failure partway still leaves one here to release */
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            return rc;
        }
        rc = PMIx_Info_list_add(answer, PMIX_DISK_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    return PMIX_SUCCESS;
}

static pmix_status_t net_stat(void *answer, char**nets,
                              pmix_netstats_t *netst)
{
    char *dptr;
    void *cache;
    int n;
    bool takeit;
    uint64_t u64;
    pmix_data_array_t darray;
    time_t sample_time;
    pmix_status_t rc;

    for (n=0; n < 3; n++) {
        time(&sample_time);
        pmix_asprintf(&dptr, "net%03d", n);
        /* a NULL list means every interface; otherwise report only the
         * ones named, the same way the real readers do */
        if (NULL == nets) {
            takeit = true;
        } else {
            takeit = (0 <= PMIx_Argv_idx(nets, dptr));
        }
        if (!takeit) {
            free(dptr);
            continue;
        }
        /* take the fields of interest */
        cache = PMIx_Info_list_start();
        // start with the network ID
        rc = PMIx_Info_list_add(cache, PMIX_NETWORK_ID, dptr, PMIX_STRING);
        free(dptr);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }

        if (netst->rcvdb) {
            u64 = 32353453;
            rc = PMIx_Info_list_add(cache, PMIX_NET_RECVD_BYTES, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (netst->rcvdp) {
            u64 = 2325325;
            rc = PMIx_Info_list_add(cache, PMIX_NET_RECVD_PCKTS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (netst->rcvde) {
            u64 = 134;
            rc = PMIx_Info_list_add(cache, PMIX_NET_RECVD_ERRS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }

        if (netst->sntb) {
            u64 = 939092;
            rc = PMIx_Info_list_add(cache, PMIX_NET_SENT_BYTES, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (netst->sntp) {
            u64 = 235235435;
            rc = PMIx_Info_list_add(cache, PMIX_NET_SENT_PCKTS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }
        if (netst->snte) {
            u64 = 23253;
            rc = PMIx_Info_list_add(cache, PMIX_NET_SENT_ERRS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                return rc;
            }
        }

        // record the sample time
        rc = PMIx_Info_list_add(cache, PMIX_NET_SAMPLE_TIME, &sample_time, PMIX_TIME);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
        // add this to the final answer
        rc = PMIx_Info_list_convert(cache, &darray);
        PMIx_Info_list_release(cache);
        if (PMIX_SUCCESS != rc) {
            /* the conversion creates its array before filling it, so a
             * failure partway still leaves one here to release */
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            return rc;
        }

        rc = PMIx_Info_list_add(answer, PMIX_NETWORK_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

static pmix_status_t node_stat(void *ilist, pmix_ndstats_t *ndst)
{
    float fval;
    pmix_status_t rc;
    time_t sample_time;

    time(&sample_time);

    /* we only care about the first three numbers */
    fval = 0.34;
    if (ndst->la) {
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_LOAD_AVG, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    fval = 1.67;
    if (ndst->la5) {
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_LOAD_AVG5, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    fval = 3.789;
    if (ndst->la15) {
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_LOAD_AVG15, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mtot) {
        fval = 17.9;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_TOTAL, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mfree) {
        fval = 12.8;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_FREE, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mbuf) {
        fval = 23.2;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_BUFFERS, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mcached) {
        fval = 1.343;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_CACHED, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mswapcached) {
        fval = 13.98;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_SWAP_CACHED, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mswaptot) {
        fval = 32.1;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_SWAP_TOTAL, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mswapfree) {
        fval = 9.3;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_SWAP_FREE, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    if (ndst->mmap) {
        fval = 0.5;
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_MAPPED, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    rc = PMIx_Info_list_add(ilist, PMIX_NODE_SAMPLE_TIME, &sample_time, PMIX_TIME);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    return PMIX_SUCCESS;
}
