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
 * Copyright (c) 2021-2025 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "pmix_config.h"

#include "pmix_common.h"
#include "src/class/pmix_hash_table.h"
#include "src/common/pmix_user_worker.h"
#include "src/include/pmix_globals.h"
#include "src/mca/pstat/base/base.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/pstat/pstat.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_error.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#    include <libproc.h>
#    include <sys/sysctl.h>
#elif defined(__FreeBSD__)
#    include <sys/param.h>
#    include <sys/sysctl.h>
#    include <sys/user.h>
#endif

static pmix_status_t add_name(pmix_pstat_names_t *names, const char *name)
{
    uint64_t key;
    size_t size;
    char **tmp;
    void *val;

    if (NULL == names->seen) {
        names->seen = PMIX_NEW(pmix_hash_table_t);
        if (NULL == names->seen) {
            return PMIX_ERR_NOMEM;
        }
        pmix_hash_table_init(names->seen, 16);
        names->seed = ((uint64_t) pmix_util_hash_seed(names) << 32) |
                      pmix_util_hash_seed(names->seen);
    }
    key = pmix_util_hash_string(names->seed, name);
    if (PMIX_SUCCESS == pmix_hash_table_get_value_uint64(names->seen, key, &val)) {
        return PMIX_SUCCESS;
    }
    if (names->n + 1 >= names->size) {
        size = 2 * names->size + 8;
        tmp = (char **) realloc(names->names, size * sizeof(char *));
        if (NULL == tmp) {
            return PMIX_ERR_NOMEM;
        }
        names->names = tmp;
        names->size = size;
    }
    names->names[names->n] = strdup(name);
    names->names[names->n + 1] = NULL;
    if (NULL == names->names[names->n]) {
        return PMIX_ERR_NOMEM;
    }
    ++names->n;
    return pmix_hash_table_set_value_uint64(names->seen, key, names->names);
}

/* Collect a device identifier.
 *
 * The info array these helpers walk is the data array carried inside the
 * caller's monitor value, and for a request that arrived from a client
 * that array came straight off the wire - nothing between the unpack and
 * here validates it. So the declared type has to be checked before the
 * value is read: PMIX_DISK_ID and PMIX_NETWORK_ID are published as char*,
 * and reading data.string out of a value the sender typed as, say,
 * PMIX_SIZE reinterprets an integer as a pointer and hands it to strdup.
 */
static void collect_id(pmix_pstat_names_t *names, const pmix_info_t *info, bool *logged)
{
    pmix_status_t rc;

    if (PMIX_STRING != info->value.type || NULL == info->value.data.string) {
        rc = PMIX_ERR_BAD_PARAM;
    } else {
        /* the device list is a filter - dropping an entry silently would
         * widen the request to every device instead of the named one.
         * Append uniquely: it names a set of devices to report, so a
         * repeated ID must not make the device appear twice in the
         * results. The op's process targets are deduplicated the same
         * way, by pid (pmix_pstat_base_targets) */
        rc = add_name(names, info->value.data.string);
    }
    /* at most one diagnostic per request. PMIX_ERROR_LOG writes to stream 0,
     * which is never off, and the array being walked is caller-supplied -
     * reporting every bad entry would let one malformed request write an
     * arbitrary number of lines to the server's stderr */
    if (PMIX_SUCCESS != rc && !*logged) {
        *logged = true;
        PMIX_ERROR_LOG(rc);
    }
}

void pmix_pstat_parse_procstats(pmix_procstats_t *pst,
                                pmix_info_t *info, size_t sz)
{
    size_t n;

    if (NULL == info) {
        PMIX_PROCSTATS_ALL(pst);
    } else {
        PMIX_PROCSTATS_INIT(pst);
        for (n = 0; n < sz; n++) {
            if (PMIx_Check_key(info[n].key, PMIX_CMD_LINE)) {
                pst->cmdline = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_OS_STATE)) {
                pst->state = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_TIME)) {
                pst->time = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_PERCENT_CPU)) {
                pst->pctcpu = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_PRIORITY)) {
                pst->pri = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_NUM_THREADS)) {
                pst->nthreads = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_PSS)) {
                pst->pss = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_VSIZE)) {
                pst->vsize = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_RSS)) {
                pst->rss = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_PEAK_VSIZE)) {
                pst->pkvsize = true;
            } else if (PMIx_Check_key(info[n].key, PMIX_PROC_CPU)) {
                pst->cpu = true;
            }
        }
    }
}

void pmix_pstat_parse_dkstats(pmix_pstat_names_t *disks, pmix_dkstats_t *dkst,
                              pmix_info_t *info, size_t sz)
{
    size_t n;
    bool logged = false;

    if (NULL == info) {
        PMIX_DKSTATS_ALL(dkst);
    } else {
        PMIX_DKSTATS_INIT(dkst);
        for (n = 0; n < sz; n++) {
            if (PMIx_Check_key(info[n].key, PMIX_DISK_ID)) {
                collect_id(disks, &info[n], &logged);

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_READ_COMPLETED)) {
                dkst->rdcompleted = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_READ_MERGED)) {
                dkst->rdmerged = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_READ_SECTORS)) {
                dkst->rdsectors = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_READ_MILLISEC)) {
                dkst->rdms = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_WRITE_COMPLETED)) {
                dkst->wrtcompleted = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_WRITE_MERGED)) {
                dkst->wrtmerged = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_WRITE_SECTORS)) {
                dkst->wrtsectors = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_WRITE_MILLISEC)) {
                dkst->wrtms = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_IO_IN_PROGRESS)) {
                dkst->ioprog = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_IO_MILLISEC)) {
                dkst->ioms = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_DISK_IO_WEIGHTED)) {
                dkst->ioweight = true;
            }
        }
    }
}

void pmix_pstat_parse_netstats(pmix_pstat_names_t *nets, pmix_netstats_t *netst,
                               pmix_info_t *info, size_t sz)
{
    size_t n;
    bool logged = false;

    if (NULL == info) {
        PMIX_NETSTATS_ALL(netst);
    } else {
        PMIX_NETSTATS_INIT(netst);
        for (n = 0; n < sz; n++) {
            if (PMIx_Check_key(info[n].key, PMIX_NETWORK_ID)) {
                collect_id(nets, &info[n], &logged);

            } else if (PMIx_Check_key(info[n].key, PMIX_NET_RECVD_BYTES)) {
                netst->rcvdb = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NET_RECVD_PCKTS)) {
                netst->rcvdp = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NET_RECVD_ERRS)) {
                netst->rcvde = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NET_SENT_BYTES)) {
                netst->sntb = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NET_SENT_PCKTS)) {
                netst->sntp = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NET_SENT_ERRS)) {
                netst->snte = true;
            }
        }
    }
}

void pmix_pstat_parse_ndstats(pmix_ndstats_t *ndst,
                              pmix_info_t *info, size_t sz)
{
    size_t n;

    if (NULL == info) {
        PMIX_NDSTATS_ALL(ndst);
    } else {
        PMIX_NDSTATS_INIT(ndst);
        for (n = 0; n < sz; n++) {
            if (PMIx_Check_key(info[n].key, PMIX_NODE_LOAD_AVG)) {
                ndst->la = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_LOAD_AVG5)) {
                ndst->la5 = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_LOAD_AVG15)) {
                ndst->la15 = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_TOTAL)) {
                ndst->mtot = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_FREE)) {
                ndst->mfree = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_BUFFERS)) {
                ndst->mbuf = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_CACHED)) {
                ndst->mcached = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_SWAP_CACHED)) {
                ndst->mswapcached = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_SWAP_TOTAL)) {
                ndst->mswaptot = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_SWAP_FREE)) {
                ndst->mswapfree = true;

            } else if (PMIx_Check_key(info[n].key, PMIX_NODE_MEM_MAPPED)) {
                ndst->mmap = true;
            }
        }
    }
}


/* ------------------------------------------------------------------ */
/* the processes a monitor samples                                     */
/* ------------------------------------------------------------------ */

pmix_status_t pmix_pstat_base_pid_owner(pid_t pid, uid_t *owner)
{
    if (0 >= pid) {
        return PMIX_ERR_NOT_FOUND;
    }
#if defined(__linux__)
    {
        char path[64];
        struct stat st;

        (void) snprintf(path, sizeof(path), "/proc/%d", (int) pid);
        if (0 != stat(path, &st)) {
            return PMIX_ERR_NOT_FOUND;
        }
        *owner = st.st_uid;
        return PMIX_SUCCESS;
    }
#elif defined(__APPLE__)
    {
        /* not proc_pidinfo, which refuses another user's process to
         * anyone but root */
        struct kinfo_proc kp;
        size_t len = sizeof(kp);
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int) pid};

        if (0 != sysctl(mib, 4, &kp, &len, NULL, 0) || sizeof(kp) != len) {
            return PMIX_ERR_NOT_FOUND;
        }
        *owner = kp.kp_eproc.e_ucred.cr_uid;
        return PMIX_SUCCESS;
    }
#elif defined(__FreeBSD__)
    {
        /* the effective uid, as ps(1) shows it. A server that does not
         * run as root is not shown another user's process while
         * security.bsd.see_other_uids is 0 - and that is no such process */
        struct kinfo_proc kp;
        size_t len = sizeof(kp);
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int) pid};

        if (0 != sysctl(mib, 4, &kp, &len, NULL, 0) || sizeof(kp) != len) {
            return PMIX_ERR_NOT_FOUND;
        }
        *owner = kp.ki_uid;
        return PMIX_SUCCESS;
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(owner);
    return PMIX_ERR_NOT_SUPPORTED;
#endif
}

pmix_status_t pmix_pstat_base_pids_of(uid_t uid, pid_t **pids, size_t *npids)
{
    pid_t *out = NULL;
    size_t n = 0, cap = 0;

    *pids = NULL;
    *npids = 0;
#if defined(__linux__)
    {
        DIR *dp;
        struct dirent *ep;
        pid_t *tmp;
        struct stat st;
        char *end;
        long val;
        int dfd;

        dp = opendir("/proc");
        if (NULL == dp) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        dfd = dirfd(dp);
        while (NULL != (ep = readdir(dp))) {
            val = strtol(ep->d_name, &end, 10);
            if ('\0' != *end || end == ep->d_name || 0 >= val) {
                continue;
            }
            if (0 != fstatat(dfd, ep->d_name, &st, 0) || st.st_uid != uid) {
                continue;
            }
            if (n == cap) {
                cap = (0 == cap) ? 64 : 2 * cap;
                tmp = (pid_t *) realloc(out, cap * sizeof(pid_t));
                if (NULL == tmp) {
                    free(out);
                    closedir(dp);
                    return PMIX_ERR_NOMEM;
                }
                out = tmp;
            }
            out[n++] = (pid_t) val;
        }
        closedir(dp);
    }
#elif defined(__APPLE__)
    {
        int nb, m;

        /* sized by a first call, with room for processes started since */
        nb = proc_listpids(PROC_UID_ONLY, (uint32_t) uid, NULL, 0);
        if (0 >= nb) {
            return PMIX_SUCCESS;
        }
        cap = (size_t) nb / sizeof(pid_t) + 32;
        out = (pid_t *) calloc(cap, sizeof(pid_t));
        if (NULL == out) {
            return PMIX_ERR_NOMEM;
        }
        nb = proc_listpids(PROC_UID_ONLY, (uint32_t) uid, out, (int) (cap * sizeof(pid_t)));
        if (0 >= nb) {
            free(out);
            return PMIX_SUCCESS;
        }
        for (m = 0; m < nb / (int) sizeof(pid_t); m++) {
            if (0 < out[m]) {
                out[n++] = out[m];
            }
        }
    }
#elif defined(__FreeBSD__)
    {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_UID, (int) uid};
        struct kinfo_proc *kp = NULL;
        size_t len = 0, m, nkp;
        int tries;

        /* one record per process, by effective uid. The table can grow
         * between asking its size and reading it, so ask for headroom and
         * try again if that was not enough */
        for (tries = 0; tries < 5; tries++) {
            if (0 != sysctl(mib, 4, NULL, &len, NULL, 0)) {
                return PMIX_ERR_NOT_SUPPORTED;
            }
            len += len / 8 + 16 * sizeof(struct kinfo_proc);
            kp = (struct kinfo_proc *) malloc(len);
            if (NULL == kp) {
                return PMIX_ERR_NOMEM;
            }
            if (0 == sysctl(mib, 4, kp, &len, NULL, 0)) {
                break;
            }
            free(kp);
            kp = NULL;
            if (ENOMEM != errno) {
                return PMIX_ERR_NOT_SUPPORTED;
            }
        }
        if (NULL == kp) {
            return PMIX_ERR_NOT_SUPPORTED;
        }
        nkp = len / sizeof(struct kinfo_proc);
        if (0 < nkp) {
            out = (pid_t *) calloc(nkp, sizeof(pid_t));
            if (NULL == out) {
                free(kp);
                return PMIX_ERR_NOMEM;
            }
            for (m = 0; m < nkp; m++) {
                if (0 < kp[m].ki_pid) {
                    out[n++] = kp[m].ki_pid;
                }
            }
        }
        free(kp);
        PMIX_HIDE_UNUSED_PARAMS(cap);
    }
#else
    PMIX_HIDE_UNUSED_PARAMS(uid, cap);
    return PMIX_ERR_NOT_SUPPORTED;
#endif
    if (0 == n) {
        free(out);
        return PMIX_SUCCESS;
    }
    *pids = out;
    *npids = n;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_pstat_base_sample_targets(void *answer, pmix_pstat_op_t *op,
                                             pmix_pstat_base_sample_fn_t fn)
{
    pmix_pstat_target_t *tgt;
    pid_t *pids;
    size_t npids, m, nprocs = 0, limit = pmix_pstat_base.max_procs;
    pmix_status_t rc;

    PMIX_LIST_FOREACH (tgt, &op->targets, pmix_pstat_target_t) {
        if (-1 != tgt->pid) {
            if (nprocs >= limit) {
                return PMIX_ERR_PARTIAL_SUCCESS;
            }
            rc = fn(answer, op, tgt, tgt->pid);
            nprocs += (PMIX_SUCCESS == rc) ? 1 : 0;
            /* PMIX_ERR_NOT_FOUND: the process is gone, or is no longer the
             * one meant. That is ordinary, and the rest still have data to
             * report, so skip it rather than abandoning the whole sample */
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                return rc;
            }
            continue;
        }
        rc = pmix_pstat_base_pids_of(tgt->owner, &pids, &npids);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        for (m = 0; m < npids; m++) {
            if (nprocs >= limit) {
                free(pids);
                return PMIX_ERR_PARTIAL_SUCCESS;
            }
            rc = fn(answer, op, tgt, pids[m]);
            nprocs += (PMIX_SUCCESS == rc) ? 1 : 0;
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                free(pids);
                return rc;
            }
        }
        free(pids);
    }
    return PMIX_SUCCESS;
}

/* the pid the host recorded for a PMIx process (PMIX_PROC_PID) */
static bool recorded_pid(const pmix_proc_t *name, pid_t *pid)
{
    pmix_cb_t cb;
    pmix_kval_t *kv;
    pmix_info_t optional;
    pmix_status_t rc;
    bool found = false;

    PMIX_INFO_LOAD(&optional, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.proc = (pmix_proc_t *) name;
    cb.key = PMIX_PROC_PID;
    cb.info = &optional;
    cb.ninfo = 1;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    if (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc) {
        kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs);
        /* PMIx_Value_get_number reads value->type without screening the
         * pointer, so the kval has to carry a value at all */
        if (NULL != kv && NULL != kv->value &&
            PMIX_SUCCESS == PMIx_Value_get_number(kv->value, pid, PMIX_PID) && 0 < *pid) {
            found = true;
        }
        if (NULL != kv) {
            PMIX_RELEASE(kv);
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&optional);
    return found;
}

/* The targets being put together, and an index of those there: a pid is
 * sampled once, and so is "every process of" one owner */
typedef struct {
    pmix_list_t *list;
    pmix_hash_table_t index;
    pmix_proc_set_t named;  /* the procs the request has named so far */
} target_set_t;

/* no pid is negative but the -1, whose key is the owner's */
static uint64_t target_key(pid_t pid, uid_t owner)
{
    return (-1 == pid) ? (UINT64_C(1) << 32 | (uint32_t) owner) : (uint32_t) pid;
}

static pmix_status_t add_target(target_set_t *targets, const pmix_proc_t *name, pid_t pid,
                                uid_t owner)
{
    pmix_pstat_target_t *t;
    uint64_t key;
    void *ptr;

    key = target_key(pid, owner);
    if (PMIX_SUCCESS == pmix_hash_table_get_value_uint64(&targets->index, key, &ptr)) {
        return PMIX_SUCCESS;
    }
    t = PMIX_NEW(pmix_pstat_target_t);
    if (NULL == t) {
        return PMIX_ERR_NOMEM;
    }
    (void) pmix_hash_table_set_value_uint64(&targets->index, key, t);
    if (NULL != name) {
        t->named = true;
        PMIX_LOAD_PROCID(&t->name, name->nspace, name->rank);
    }
    t->pid = pid;
    t->owner = owner;
    pmix_list_append(targets->list, &t->super);
    return PMIX_SUCCESS;
}

/* Is this proc named for the first time? The set keeps the address of the
 * name, which the request holds until its sample has been taken */
static bool named_first(target_set_t *targets, const pmix_proc_t *proc, pmix_status_t *rc)
{
    if (pmix_proc_set_has(&targets->named, proc->nspace, proc->rank, NULL)) {
        return false;
    }
    *rc = pmix_proc_set_add(&targets->named, proc->nspace, proc->rank, 0);
    return true;
}

/* one PMIx process of this node, at the pid its host recorded - skipped
 * if there is none */
static pmix_status_t add_named(target_set_t *targets, pmix_namespace_t *nptr,
                               pmix_rank_info_t *info)
{
    pmix_proc_t name;
    pid_t pid;

    PMIX_LOAD_PROCID(&name, nptr->nspace, info->pname.rank);
    if (!recorded_pid(&name, &pid)) {
        return PMIX_SUCCESS;
    }
    /* the process must still be the user's the host registered it as when
     * it is read - the recorded pid outlives the process, and is reused */
    return add_target(targets, &name, pid, info->uid);
}

/* every local process of this job that its host recorded a pid for */
static pmix_status_t add_job(target_set_t *targets, pmix_namespace_t *nptr)
{
    pmix_rank_info_t *info;
    pmix_status_t rc;

    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
        rc = add_named(targets, nptr, info);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    return PMIX_SUCCESS;
}

static pmix_namespace_t *find_nspace(const char *nspace)
{
    pmix_namespace_t *ns;

    /* an exact comparison - PMIX_CHECK_NSPACE treats an empty name as a
     * wildcard */
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (NULL != ns->nspace && 0 == strncmp(ns->nspace, nspace, PMIX_MAX_NSLEN)) {
            return ns;
        }
    }
    return NULL;
}

/* A list of targets with nothing in it asks for everything, on every node -
 * see pmix_monitor_processing(). Our part is what we have here */
static bool names_nothing(const pmix_info_t *dir)
{
    const pmix_data_array_t *da = dir->value.data.darray;

    return NULL == da || NULL == da->array || 0 == da->size;
}

static pmix_status_t get_targets(const pmix_proc_t *requestor, const pmix_info_t directives[],
                                 size_t ndirs, target_set_t *targets)
{
    pmix_peer_t *rpeer;
    pmix_namespace_t *nptr;
    pmix_proc_t *procs;
    pmix_node_pid_t *ppid;
    pmix_rank_info_t *info;
    bool host, given = false, every = false;
    uid_t uid, owner;
    gid_t gid;
    size_t n, m, sz;
    pmix_status_t rc;

    rc = pmix_server_access_requester(requestor, directives, ndirs, &rpeer, &host, &uid, &gid);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    for (n = 0; NULL != directives && n < ndirs; n++) {
        if (PMIx_Check_key(directives[n].key, PMIX_MONITOR_TARGET_PROCS)) {
            if (PMIX_DATA_ARRAY != directives[n].value.type) {
                return PMIX_ERR_BAD_PARAM;
            }
            if (names_nothing(&directives[n])) {
                every = true;
                continue;
            }
            if (PMIX_PROC != directives[n].value.data.darray->type) {
                return PMIX_ERR_BAD_PARAM;
            }
            given = true;
            procs = (pmix_proc_t *) directives[n].value.data.darray->array;
            sz = directives[n].value.data.darray->size;
            for (m = 0; m < sz; m++) {
                if (!named_first(targets, &procs[m], &rc)) {
                    continue;
                }
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
                nptr = find_nspace(procs[m].nspace);
                if (NULL == nptr) {
                    /* not a job of this node's - the host covers others */
                    continue;
                }
                if (!pmix_server_access_requester_may(rpeer, host, uid, gid, nptr)) {
                    return PMIX_ERR_NO_PERMISSIONS;
                }
                if (PMIX_RANK_WILDCARD == procs[m].rank) {
                    rc = add_job(targets, nptr);
                } else {
                    /* only a rank of this node's */
                    rc = PMIX_SUCCESS;
                    PMIX_LIST_FOREACH (info, &nptr->ranks, pmix_rank_info_t) {
                        if (info->pname.rank == procs[m].rank) {
                            rc = add_named(targets, nptr, info);
                            break;
                        }
                    }
                }
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
            }

        } else if (PMIx_Check_key(directives[n].key, PMIX_MONITOR_TARGET_PIDS)) {
            if (PMIX_DATA_ARRAY != directives[n].value.type) {
                return PMIX_ERR_BAD_PARAM;
            }
            if (names_nothing(&directives[n])) {
                every = true;
                continue;
            }
            if (PMIX_NODE_PID != directives[n].value.data.darray->type) {
                return PMIX_ERR_BAD_PARAM;
            }
            given = true;
            ppid = (pmix_node_pid_t *) directives[n].value.data.darray->array;
            sz = directives[n].value.data.darray->size;
            for (m = 0; m < sz; m++) {
                /* a nodeid that was not given - to us or in the request -
                 * names no node */
                if ((UINT32_MAX == ppid[m].nodeid || ppid[m].nodeid != pmix_globals.nodeid) &&
                    !pmix_check_local(ppid[m].hostname)) {
                    continue;
                }
                if (-1 == ppid[m].pid) {
                    /* every process with the requester's uid - found
                     * afresh at each sample, as processes come and go */
                    rc = add_target(targets, NULL, -1, uid);
                } else {
                    rc = pmix_pstat_base_pid_owner(ppid[m].pid, &owner);
                    /* no such process, or not the requester's - either
                     * way there is nothing to report, and the two are
                     * answered alike */
                    if (PMIX_ERR_NOT_FOUND == rc ||
                        (PMIX_SUCCESS == rc && !host && owner != uid)) {
                        continue;
                    }
                    if (PMIX_SUCCESS != rc) {
                        return rc;
                    }
                    /* it must still be this owner's when it is read */
                    rc = add_target(targets, NULL, ppid[m].pid, owner);
                }
                if (PMIX_SUCCESS != rc) {
                    return rc;
                }
            }
        }
    }

    if (!given || every) {
        /* every PMIx process of this node, in the jobs the requester may
         * access */
        PMIX_LIST_FOREACH (nptr, &pmix_globals.nspaces, pmix_namespace_t) {
            if (NULL == nptr->nspace ||
                !pmix_server_access_requester_may(rpeer, host, uid, gid, nptr)) {
                continue;
            }
            rc = add_job(targets, nptr);
            if (PMIX_SUCCESS != rc) {
                return rc;
            }
        }
    }
    return PMIX_SUCCESS;
}

pmix_status_t pmix_pstat_base_targets(const pmix_proc_t *requestor,
                                      const pmix_info_t directives[], size_t ndirs,
                                      pmix_list_t *targets)
{
    target_set_t set;
    pmix_pstat_target_t *t;
    pmix_status_t rc;

    set.list = targets;
    PMIX_CONSTRUCT(&set.index, pmix_hash_table_t);
    pmix_hash_table_init(&set.index, 256);
    PMIX_LIST_FOREACH (t, targets, pmix_pstat_target_t) {
        (void) pmix_hash_table_set_value_uint64(&set.index, target_key(t->pid, t->owner), t);
    }
    rc = pmix_proc_set_init(&set.named, 0, false);
    if (PMIX_SUCCESS == rc) {
        rc = get_targets(requestor, directives, ndirs, &set);
        pmix_proc_set_fini(&set.named);
    }
    PMIX_DESTRUCT(&set.index);
    return rc;
}

pmix_status_t pmix_pstat_base_may_add(const pmix_proc_t *requestor)
{
    pmix_pstat_op_t *op;
    int held = 0;

    if (NULL == requestor ||
        (0 == strncmp(requestor->nspace, pmix_globals.myid.nspace, PMIX_MAX_NSLEN) &&
         requestor->rank == pmix_globals.myid.rank)) {
        return PMIX_SUCCESS;
    }
    /* compared exactly - PMIX_CHECK_NSPACE takes an empty namespace as
     * a wildcard */
    PMIX_LIST_FOREACH (op, &pmix_pstat_base.ops, pmix_pstat_op_t) {
        if (0 == strncmp(op->requestor.nspace, requestor->nspace, PMIX_MAX_NSLEN) &&
            op->requestor.rank == requestor->rank) {
            ++held;
        }
    }
    if (held >= pmix_pstat_base.max_per_peer) {
        pmix_output_verbose(2, pmix_pstat_base_framework.framework_output,
                            "pstat: %s already holds %d periodic monitors - refused",
                            PMIX_NAME_PRINT(requestor), held);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    return PMIX_SUCCESS;
}

static void deliver(pmix_pstat_sample_t *s);

void pmix_pstat_base_peer_lost(struct pmix_peer_t *p)
{
    pmix_peer_t *peer = (pmix_peer_t *) p;
    pmix_pstat_op_t *op, *opnext;
    pmix_pstat_user_t *user;
    pmix_pstat_sample_t *s, *snext;
    pmix_peer_t *pr;
    int n;

    if (NULL == pmix_pstat_base.evbase || NULL == peer || NULL == peer->info ||
        NULL == peer->info->pname.nspace) {
        return;
    }
    /* The monitors are the name's, and end when no live connection under
     * it remains */
    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        pr = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL == pr || pr == peer || NULL == pr->info || pr->finalized || 0 > pr->sd) {
            continue;
        }
        if (0 == strncmp(pr->info->pname.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN) &&
            pr->info->pname.rank == peer->info->pname.rank) {
            return;
        }
    }
    PMIX_LIST_FOREACH_SAFE (op, opnext, &pmix_pstat_base.ops, pmix_pstat_op_t) {
        /* compared exactly, as a cancel is - PMIX_CHECK_NSPACE treats an
         * empty name as a wildcard */
        if (0 == strncmp(op->requestor.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN) &&
            op->requestor.rank == peer->info->pname.rank) {
            pmix_pstat_base_end(op);
        }
    }
    /* and so do the requests still waiting for their turn */
    PMIX_LIST_FOREACH (user, &pmix_pstat_base.users, pmix_pstat_user_t) {
        PMIX_LIST_FOREACH_SAFE (s, snext, &user->waiting, pmix_pstat_sample_t) {
            if (!s->repeat &&
                0 == strncmp(s->op->requestor.nspace, peer->info->pname.nspace, PMIX_MAX_NSLEN) &&
                s->op->requestor.rank == peer->info->pname.rank) {
                pmix_list_remove_item(&user->waiting, &s->super);
                s->status = PMIX_ERR_LOST_CONNECTION;
                deliver(s);
            }
        }
    }
}

/* ---- taking samples ----
 *
 * The progress thread decides what is sampled and for whom, and delivers
 * what was found. Reading it is work for a thread of the user who asked
 * (src/common/pmix_user_worker.h): a process list can be long, and the
 * kernel can be slow to give a process's memory map.
 *
 * A user has one sample under way at a time. The rest wait here, not with
 * the thread, so that the processes a request covers are looked up when its
 * turn comes: a waiting request takes little memory whatever it covers. */

static void next_sample(pmix_pstat_user_t *user);

/* on the user's thread */
static void take_sample(void *arg)
{
    pmix_pstat_sample_t *s = (pmix_pstat_sample_t *) arg;
    pmix_pstat_op_t *op = s->op;
    pmix_data_array_t darray;
    pmix_status_t rc = PMIX_SUCCESS;
    bool partial = false;
    void *answer;

    s->taken = true;
    answer = PMIx_Info_list_start();
    if (s->repeat) {
        /* Avoid the default event, and target the notification solely to
         * the requestor. Without both the sample would go to every
         * handler in the job */
        rc = PMIx_Info_list_add(answer, PMIX_EVENT_NON_DEFAULT, NULL, PMIX_BOOL);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Info_list_add(answer, PMIX_EVENT_CUSTOM_RANGE, &op->requestor, PMIX_PROC);
        }
    } else if (op->node) {
        rc = PMIx_Info_list_add(answer, PMIX_HOSTNAME, op->hostname, PMIX_STRING);
        if (PMIX_SUCCESS == rc) {
            rc = PMIx_Info_list_add(answer, PMIX_NODEID, &op->nodeid, PMIX_UINT32);
        }
    }
    if (PMIX_SUCCESS == rc) {
        rc = op->collect(op, answer);
        if (PMIX_ERR_PARTIAL_SUCCESS == rc) {
            partial = true;
            rc = PMIX_SUCCESS;
        }
    }
    if (PMIX_SUCCESS != rc) {
        PMIx_Info_list_release(answer);
        s->status = rc;
        return;
    }
    rc = PMIx_Info_list_convert(answer, &darray);
    PMIx_Info_list_release(answer);
    if (PMIX_SUCCESS != rc) {
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        /* finding nothing is not an error */
        s->status = (PMIX_ERR_EMPTY == rc) ? PMIX_SUCCESS : rc;
        return;
    }
    if (!s->repeat && op->node) {
        /* with two items those are the hostname and nodeID from above, and
         * nothing was found */
        if (2 < darray.size) {
            PMIX_INFO_CREATE(s->results, 1);
            if (NULL != s->results) {
                PMIX_INFO_LOAD(s->results, PMIX_NODE_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
                s->nresults = 1;
            }
        }
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
    } else {
        s->results = (pmix_info_t *) darray.array;
        s->nresults = darray.size;
    }
    s->status = partial ? PMIX_ERR_PARTIAL_SUCCESS : PMIX_SUCCESS;
}

static void notified(pmix_status_t status, void *cbdata)
{
    pmix_pstat_sample_t *s = (pmix_pstat_sample_t *) cbdata;
    PMIX_HIDE_UNUSED_PARAMS(status);

    PMIX_RELEASE(s);
}

static void submit(pmix_pstat_op_t *op, pmix_pstat_sample_t *s, pmix_pstat_user_t *user);

static pmix_pstat_user_t *find_user(uid_t uid, bool create)
{
    pmix_pstat_user_t *user;

    PMIX_LIST_FOREACH (user, &pmix_pstat_base.users, pmix_pstat_user_t) {
        if (uid == user->uid) {
            return user;
        }
    }
    if (!create) {
        return NULL;
    }
    user = PMIX_NEW(pmix_pstat_user_t);
    if (NULL != user) {
        user->uid = uid;
        pmix_list_append(&pmix_pstat_base.users, &user->super);
    }
    return user;
}

/* an op's timer: take another sample, unless the last is not over yet */
static void tick(int sd, short args, void *cbdata)
{
    pmix_pstat_op_t *op = (pmix_pstat_op_t *) cbdata;
    pmix_pstat_sample_t *s;
    pmix_pstat_user_t *user;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    if (op->sampling || op->ended) {
        return;
    }
    user = find_user(op->uid, true);
    s = (NULL == user) ? NULL : PMIX_NEW(pmix_pstat_sample_t);
    if (NULL == s) {
        return;
    }
    s->repeat = true;
    submit(op, s, user);
}

/* Report a sample, and give up the caller's hold on it */
static void deliver(pmix_pstat_sample_t *s)
{
    pmix_pstat_op_t *op = s->op;
    pmix_info_t *results;
    size_t nresults;
    pmix_status_t rc, status;
    bool over;

    op->sampling = false;
    if (s->repeat) {
        if (op->ended || pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
            /* nobody wants it any more */
        } else if (PMIX_SUCCESS != s->status && PMIX_ERR_PARTIAL_SUCCESS != s->status) {
            PMIX_ERROR_LOG(s->status);
        } else if (NULL != s->results) {
            rc = PMIx_Notify_event(op->eventcode, &pmix_globals.myid, PMIX_RANGE_CUSTOM,
                                   s->results, s->nresults, notified, s);
            if (PMIX_SUCCESS == rc) {
                return;
            }
            PMIX_ERROR_LOG(rc);
        }
        PMIX_RELEASE(s);
        return;
    }

    /* cancelled, or left by its requester, while this was being taken */
    over = (0 < op->rate && op->ended);
    if (0 < op->rate && !op->ended) {
        if (PMIX_SUCCESS == s->status || PMIX_ERR_PARTIAL_SUCCESS == s->status) {
            PMIX_PSTAT_OP_START(op, op->rate, tick);
        } else {
            pmix_pstat_base_end(op);
        }
    }
    results = s->results;
    nresults = s->nresults;
    s->results = NULL;
    s->nresults = 0;
    status = s->status;
    if (over && (PMIX_SUCCESS == status || PMIX_ERR_PARTIAL_SUCCESS == status)) {
        status = PMIX_OPERATION_SUCCEEDED;
    }
    s->cbfunc(status, results, nresults, s->cbdata);
    PMIX_RELEASE(s);
}

/* This sample is not with the user's thread any more */
static pmix_pstat_user_t *not_running(pmix_pstat_sample_t *s)
{
    pmix_pstat_user_t *user = find_user(s->op->uid, false);

    if (NULL != user && s == user->running) {
        user->running = NULL;
        PMIX_RELEASE(s);
    }
    return user;
}

/* the user's thread is done with a sample */
static void sample_taken(void *arg)
{
    pmix_pstat_sample_t *s = (pmix_pstat_sample_t *) arg;
    pmix_pstat_user_t *user = not_running(s);

    PMIX_RETAIN(s);
    deliver(s);
    /* in a shutdown nothing more is started - see pmix_pstat_base_stop() */
    if (NULL != user && !pmix_atomic_check_bool(&pmix_globals.progress_thread_stopped)) {
        next_sample(user);
    }
}

static void drop_sample(void *arg)
{
    pmix_pstat_sample_t *s = (pmix_pstat_sample_t *) arg;

    if (!s->taken) {
        /* The library is shutting down, and it never had its turn. One
         * that did is answered by pmix_pstat_base_stop() if it is not over:
         * this is then its own thread */
        (void) not_running(s);
        PMIX_RETAIN(s);
        s->status = PMIX_ERR_NOT_AVAILABLE;
        deliver(s);
    }
    PMIX_RELEASE(s);
}

/* Give a user's thread the next sample waiting, if it has none now. A user
 * with nothing left is forgotten, so do not touch "user" after this */
static void next_sample(pmix_pstat_user_t *user)
{
    pmix_pstat_sample_t *s;
    pmix_pstat_op_t *op;
    pmix_status_t rc;

    while (NULL == user->running) {
        s = (pmix_pstat_sample_t *) pmix_list_remove_first(&user->waiting);
        if (NULL == s) {
            pmix_list_remove_item(&pmix_pstat_base.users, &user->super);
            PMIX_RELEASE(user);
            return;
        }
        op = s->op;
        rc = PMIX_SUCCESS;
        if (s->repeat && op->ended) {
            op->sampling = false;
            PMIX_RELEASE(s);
            continue;
        }
        if (!s->repeat && op->procs) {
            /* which processes, and which of them the requester may see */
            rc = pmix_pstat_base_targets(&op->requestor, s->directives, s->ndirs, &op->targets);
        }
        if (PMIX_SUCCESS == rc) {
            /* deliver() may be reached before this returns to us only on
             * the progress thread, which is where we are */
            PMIX_RETAIN(s);
            user->running = s;
            rc = pmix_user_worker_submit(user->uid, PMIX_USER_WORKER_SAMPLES, take_sample,
                                         sample_taken, drop_sample, s);
            if (PMIX_SUCCESS == rc) {
                return;
            }
            user->running = NULL;
            PMIX_RELEASE(s);
        }
        s->status = rc;
        deliver(s);
    }
}

/* on the progress thread, to start what was asked for once its caller has
 * returned */
static void start_user(int sd, short args, void *cbdata)
{
    pmix_shift_caddy_t *cd = (pmix_shift_caddy_t *) cbdata;
    pmix_pstat_user_t *user;
    PMIX_HIDE_UNUSED_PARAMS(sd, args);

    user = find_user((uid_t) cd->sessionid, false);
    if (NULL != user) {
        next_sample(user);
    }
    PMIX_RELEASE(cd);
}

static void submit(pmix_pstat_op_t *op, pmix_pstat_sample_t *s, pmix_pstat_user_t *user)
{
    pmix_shift_caddy_t *cd;

    PMIX_RETAIN(op);
    s->op = op;
    op->sampling = true;
    pmix_list_append(&user->waiting, &s->super);
    if (NULL == user->running) {
        cd = PMIX_NEW(pmix_shift_caddy_t);
        cd->sessionid = (uint32_t) op->uid; /* the one uint32_t it has */
        PMIX_THREADSHIFT(cd, start_user);
    }
}

/* Is this the name of a client or tool of ours that has no open connection
 * left? A name we hold no peer for is that of a requester elsewhere */
static bool requester_left(const pmix_proc_t *requestor)
{
    pmix_peer_t *peer;
    bool left = false;
    int n;

    for (n = 0; n < pmix_server_globals.clients.size; n++) {
        peer = (pmix_peer_t *) pmix_pointer_array_get_item(&pmix_server_globals.clients, n);
        if (NULL == peer || NULL == peer->info || NULL == peer->info->pname.nspace ||
            0 != strncmp(peer->info->pname.nspace, requestor->nspace, PMIX_MAX_NSLEN) ||
            peer->info->pname.rank != requestor->rank) {
            continue;
        }
        if (!peer->closed) {
            return false;
        }
        left = true;
    }
    return left;
}

pmix_status_t pmix_pstat_base_start(pmix_pstat_op_t *op, pmix_pstat_base_collect_fn_t collect,
                                    const pmix_info_t directives[], size_t ndirs,
                                    pmix_pstat_base_cbfunc_t cbfunc, void *cbdata)
{
    pmix_pstat_sample_t *s;
    pmix_pstat_user_t *user;
    pmix_peer_t *peer;
    bool host;
    gid_t gid;

    op->collect = collect;
    if (NULL != pmix_globals.hostname) {
        op->hostname = strdup(pmix_globals.hostname);
    }
    op->nodeid = pmix_globals.nodeid;
    /* A requester that cannot be told is refused where that matters, when
     * the processes it may see are looked up. The rest is on our own
     * thread */
    if (PMIX_SUCCESS != pmix_server_access_requester(&op->requestor, directives, ndirs, &peer,
                                                     &host, &op->uid, &gid)) {
        op->uid = geteuid();
    }
    /* one whose connection closed on the way here has left already, and
     * nothing would end its monitor */
    if (requester_left(&op->requestor)) {
        PMIX_RELEASE(op);
        return PMIX_ERR_LOST_CONNECTION;
    }
    user = find_user(op->uid, true);
    s = (NULL == user) ? NULL : PMIX_NEW(pmix_pstat_sample_t);
    if (NULL == s) {
        PMIX_RELEASE(op);
        return PMIX_ERR_NOMEM;
    }
    if (PMIX_COUNT_LIMIT <= pmix_list_get_size(&user->waiting)) {
        PMIX_RELEASE(s);
        PMIX_RELEASE(op);
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    s->directives = directives;
    s->ndirs = ndirs;
    s->cbfunc = cbfunc;
    s->cbdata = cbdata;
    submit(op, s, user);
    if (0 < op->rate) {
        /* from here on it can be cancelled, and ends with its requester */
        pmix_list_append(&pmix_pstat_base.ops, &op->super);
    } else {
        /* the sample has the one reference that is needed */
        PMIX_RELEASE(op);
    }
    return PMIX_SUCCESS;
}

void pmix_pstat_base_stop(void)
{
    pmix_pstat_sample_t *s;
    pmix_pstat_user_t *user;

    while (0 < pmix_list_get_size(&pmix_pstat_base.ops)) {
        pmix_pstat_base_end((pmix_pstat_op_t *) pmix_list_get_first(&pmix_pstat_base.ops));
    }
    while (NULL != (user = (pmix_pstat_user_t *) pmix_list_remove_first(&pmix_pstat_base.users))) {
        s = user->running;
        if (NULL != s) {
            /* pmix_user_worker_finalize() gave up on it. What the thread
             * finds is dropped, and it does not touch these */
            if (!s->repeat) {
                s->cbfunc(PMIX_ERR_NOT_AVAILABLE, NULL, 0, s->cbdata);
            }
            user->running = NULL;
            PMIX_RELEASE(s);
        }
        while (NULL != (s = (pmix_pstat_sample_t *) pmix_list_remove_first(&user->waiting))) {
            s->status = PMIX_ERR_NOT_AVAILABLE;
            deliver(s);
        }
        PMIX_RELEASE(user);
    }
}

void pmix_pstat_base_end(pmix_pstat_op_t *op)
{
    op->ended = true;
    if (op->active) {
        pmix_event_del(&op->ev);
        op->active = false;
    }
    pmix_list_remove_item(&pmix_pstat_base.ops, &op->super);
    PMIX_RELEASE(op);
}

/* Collect what an op asks for. This runs on a thread of the requester's
 * user - see pmix_pstat_base_readers_t */
static pmix_status_t collect(pmix_pstat_op_t *op, void *answer)
{
    void *ilist;
    pmix_status_t rc;
    pmix_data_array_t darray;
    pmix_procstats_t zproc;
    pmix_ndstats_t znd;
    pmix_netstats_t znet;
    pmix_dkstats_t zdk;
    bool nettaken = false, dktaken = false, partial = false;

    PMIX_PROCSTATS_INIT(&zproc);
    PMIX_NDSTATS_INIT(&znd);
    PMIX_NETSTATS_INIT(&znet);
    PMIX_DKSTATS_INIT(&zdk);

    // check for pstat request
    if (0 != memcmp(&op->pstats, &zproc, sizeof(pmix_procstats_t))) {
        rc = pmix_pstat_base_sample_targets(answer, op, op->readers->proc);
        if (PMIX_ERR_PARTIAL_SUCCESS == rc) {
            partial = true;
        } else if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    // check for node stats
    if (0 != memcmp(&op->ndstats, &znd, sizeof(pmix_ndstats_t))) {
        ilist = PMIx_Info_list_start();
        // start with hostname
        rc = PMIx_Info_list_add(ilist, PMIX_HOSTNAME, op->hostname, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(ilist);
            return rc;
        }
        // add our nodeID
        rc = PMIx_Info_list_add(ilist, PMIX_NODEID, &op->nodeid, PMIX_UINT32);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(ilist);
            return rc;
        }
        // collect the stats
        rc = op->readers->node(ilist, &op->ndstats);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            PMIx_Info_list_release(ilist);
            return rc;
        }
        if (0 != memcmp(&op->netstats, &znet, sizeof(pmix_netstats_t))) {
            nettaken = true;
            rc = op->readers->net(ilist, op->nets.names, &op->netstats);
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                PMIx_Info_list_release(ilist);
                return rc;
            }
        }
        if (0 != memcmp(&op->dkstats, &zdk, sizeof(pmix_dkstats_t))) {
            dktaken = true;
            rc = op->readers->disk(ilist, op->disks.names, &op->dkstats);
            if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
                PMIx_Info_list_release(ilist);
                return rc;
            }
        }
        // add this to the final answer
        rc = PMIx_Info_list_convert(ilist, &darray);
        PMIx_Info_list_release(ilist);
        if (PMIX_SUCCESS != rc) {
            /* the conversion creates its array before filling it, so a
             * failure partway still leaves one here to release */
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            return rc;
        }
        rc = PMIx_Info_list_add(answer, PMIX_NODE_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    // check for net stats
    if (!nettaken && 0 != memcmp(&op->netstats, &znet, sizeof(pmix_netstats_t))) {
        rc = op->readers->net(answer, op->nets.names, &op->netstats);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            return rc;
        }
    }

    // check for disk stats
    if (!dktaken && 0 != memcmp(&op->dkstats, &zdk, sizeof(pmix_dkstats_t))) {
        rc = op->readers->disk(answer, op->disks.names, &op->dkstats);
        if (PMIX_SUCCESS != rc && PMIX_ERR_NOT_FOUND != rc) {
            return rc;
        }
    }
    return partial ? PMIX_ERR_PARTIAL_SUCCESS : PMIX_SUCCESS;
}

/* The monitor's value carries the list of fields being requested as a
 * data array. For a client request that value came off the wire, and
 * nothing between the unpack in pmix_server_monitor() and here looks at
 * it - so check the declared type before reading data.darray, or a value
 * the sender typed as, say, an integer hands us those bytes as a
 * pointer. An absent value (PMIX_UNDEF) is not malformed: it is how a
 * caller asks for every field in the category, which is what the base
 * parse helpers do when handed a NULL array. */
static pmix_status_t monitor_fields(const pmix_info_t *monitor,
                                    pmix_info_t **iptr, size_t *sz)
{
    *iptr = NULL;
    *sz = 0;

    if (PMIX_UNDEF == monitor->value.type) {
        return PMIX_SUCCESS;
    }
    /* A data array holding nothing asks for every field, as a NULL array
     * does - whatever element type it declares, since it has no elements
     * to read. Callers have long asked for "everything" with an empty
     * array typed PMIX_PROC or PMIX_STRING (the examples do), and refusing
     * that broke every one of them */
    if (PMIX_DATA_ARRAY == monitor->value.type &&
        (NULL == monitor->value.data.darray || 0 == monitor->value.data.darray->size)) {
        return PMIX_SUCCESS;
    }
    /* otherwise the fields must be a data array of pmix_info_t */
    if (PMIX_DATA_ARRAY != monitor->value.type ||
        NULL == monitor->value.data.darray ||
        PMIX_INFO != monitor->value.data.darray->type ||
        (0 < monitor->value.data.darray->size &&
         NULL == monitor->value.data.darray->array)) {
        return PMIX_ERR_BAD_PARAM;
    }
    *iptr = (pmix_info_t*)monitor->value.data.darray->array;
    *sz = monitor->value.data.darray->size;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_pstat_base_query(const pmix_pstat_base_readers_t *readers,
                                    pmix_proc_t *requestor, const pmix_info_t *monitor,
                                    pmix_status_t eventcode,
                                    const pmix_info_t directives[], size_t ndirs,
                                    pmix_pstat_base_cbfunc_t cbfunc, void *cbdata)
{
    pmix_info_t *iptr;
    size_t sz;
    size_t n;
    pmix_status_t rc;
    pmix_pstat_op_t *op, *opnext;
    const char *id;

    if (PMIx_Check_key(monitor->key, PMIX_MONITOR_CANCEL)) {
        // cancel an existing monitor operation - ID must be the provided value,
        // and a NULL one cancels every operation the requestor started
        if (PMIX_STRING != monitor->value.type) {
            return PMIX_ERR_BAD_PARAM;
        }
        id = monitor->value.data.string;
        // cycle through our list of ops operations
        if (0 == pmix_list_get_size(&pmix_pstat_base.ops)) {
            // we don't have any operations - this is okay
            return PMIX_OPERATION_SUCCEEDED;
        }
        PMIX_LIST_FOREACH_SAFE(op, opnext, &pmix_pstat_base.ops, pmix_pstat_op_t) {
            /* A monitor is cancelled only by the process that started it,
             * compared exactly rather than with PMIX_CHECK_NSPACE, which
             * treats an empty namespace as a wildcard */
            if (NULL == requestor ||
                0 != strncmp(op->requestor.nspace, requestor->nspace, PMIX_MAX_NSLEN) ||
                op->requestor.rank != requestor->rank) {
                continue;
            }
            if (NULL == id) {
                pmix_pstat_base_end(op);
                continue;
            }
            /* an op only carries an id if the request that created it
             * supplied one - a rate with no PMIX_MONITOR_ID is legal and
             * leaves it NULL, so only a cancel of everything ends it */
            if (NULL != op->id && 0 == strcmp(id, op->id)) {
                // terminate this operation
                pmix_pstat_base_end(op);
                return PMIX_OPERATION_SUCCEEDED;
            }
        }
        // no operation left to cancel - this is okay
        return PMIX_OPERATION_SUCCEEDED;
    }

    op = PMIX_NEW(pmix_pstat_op_t);
    memcpy(&op->requestor, requestor, sizeof(pmix_proc_t));
    op->eventcode = eventcode;

    for (n=0; n < ndirs; n++) {
        // did they give us an ID for this request?
        if (PMIx_Check_key(directives[n].key, PMIX_MONITOR_ID)) {
            if (PMIX_STRING != directives[n].value.type ||
                NULL == directives[n].value.data.string) {
                PMIX_RELEASE(op);
                return PMIX_ERR_BAD_PARAM;
            }
            if (NULL == op->id) {
                /* nothing stops a caller from naming the monitor twice;
                 * the first name wins, and overwriting would lose the
                 * string we already took */
                op->id = strdup(directives[n].value.data.string);
            }

        } else if (PMIx_Check_key(directives[n].key, PMIX_MONITOR_RESOURCE_RATE)) {
            // they are asking us to update it at regular intervals
            rc = PMIx_Value_get_number(&directives[n].value, (void*)&op->rate, PMIX_UINT32);
            if (PMIX_SUCCESS != rc) {
                PMIX_RELEASE(op);
                return rc;
            }
        }
        if (NULL != op->id && 0 < op->rate) {
            // don't keep searching if unnecessary
            break;
        }
    }

    // a monitor that repeats is one more timer we service until it ends
    if (0 < op->rate) {
        rc = pmix_pstat_base_may_add(requestor);
        if (PMIX_SUCCESS != rc) {
            PMIX_RELEASE(op);
            return rc;
        }
    }

    op->readers = readers;

    // see what data we are being asked to collect - and which values of it
    // are to be returned
    if (PMIx_Check_key(monitor->key, PMIX_MONITOR_PROC_RESOURCE_USAGE)) {
        rc = monitor_fields(monitor, &iptr, &sz);
        if (PMIX_SUCCESS == rc) {
            pmix_pstat_parse_procstats(&op->pstats, iptr, sz);
            op->procs = true;
        }

    } else if (PMIx_Check_key(monitor->key, PMIX_MONITOR_NODE_RESOURCE_USAGE)) {
        rc = monitor_fields(monitor, &iptr, &sz);
        if (PMIX_SUCCESS == rc) {
            // might include net and disk values
            pmix_pstat_parse_ndstats(&op->ndstats, iptr, sz);
            pmix_pstat_parse_netstats(&op->nets, &op->netstats, iptr, sz);
            pmix_pstat_parse_dkstats(&op->disks, &op->dkstats, iptr, sz);
            op->node = true;
        }

    } else if (PMIx_Check_key(monitor->key, PMIX_MONITOR_DISK_RESOURCE_USAGE)) {
        rc = monitor_fields(monitor, &iptr, &sz);
        if (PMIX_SUCCESS == rc) {
            // any provided disk IDs and/or stat specifications
            pmix_pstat_parse_dkstats(&op->disks, &op->dkstats, iptr, sz);
        }

    } else if (PMIx_Check_key(monitor->key, PMIX_MONITOR_NET_RESOURCE_USAGE)) {
        rc = monitor_fields(monitor, &iptr, &sz);
        if (PMIX_SUCCESS == rc) {
            // any provided network IDs and/or stat specifications
            pmix_pstat_parse_netstats(&op->nets, &op->netstats, iptr, sz);
        }

    } else {
        // the monitor key matched none of the statistics we collect - say so
        // rather than reporting a spurious success, so the caller can fall
        // back to the host (or another framework)
        rc = PMIX_ERR_NOT_SUPPORTED;
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(op);
        return rc;
    }
    return pmix_pstat_base_start(op, collect, directives, ndirs, cbfunc, cbdata);
}
