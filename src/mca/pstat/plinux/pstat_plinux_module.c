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
 * Copyright (c) 2006-2020 Cisco Systems, Inc.  All rights reserved
 * Copyright (c) 2013      Los Alamos National Security, LLC.  All rights reserved.
 * Copyright (c) 2013-2019 Intel, Inc.  All rights reserved.
 * Copyright (c) 2015      Research Organization for Information Science
 *                         and Technology (RIST). All rights reserved.
 *
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "pmix_config.h"
#include "pmix_common.h"

/* This component will only be compiled on Linux, where we are
   guaranteed to have <unistd.h> and friends */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef HAVE_SYS_TIME_H
#    include <sys/time.h>
#endif

#include <sys/param.h> /* for HZ to convert jiffies to actual time */

#include "src/include/pmix_globals.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_printf.h"

#include "src/mca/pstat/base/base.h"
#include "pstat_plinux.h"

/*
 * API functions
 */
static pmix_status_t plinux_module_init(void);
static pmix_status_t query(pmix_proc_t *requestor,
                           const pmix_info_t *monitor, pmix_status_t error,
                           const pmix_info_t directives[], size_t ndirs,
                           pmix_pstat_base_cbfunc_t cbfunc, void *cbdata);
static pmix_status_t plinux_module_fini(void);

/*
 * Plinux pstat module
 */
const pmix_pstat_base_module_t pmix_pstat_plinux_module = {
    /* Initialization function */
    .init = plinux_module_init,
    .query = query,
    .finalize = plinux_module_fini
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

#define PMIX_STAT_MAX_LENGTH 1024

/* Local functions */
static char *local_getline(FILE *fp, char *input);
static char *local_stripper(char *data);
static void local_getfields(char *data, char ***fields);

/* Local data */

static pmix_status_t plinux_module_init(void)
{
    return PMIX_SUCCESS;
}

static pmix_status_t plinux_module_fini(void)
{
    return PMIX_SUCCESS;
}

static char *next_field(char *ptr, int barrier)
{
    int i = 0;

    /* we are probably pointing to the last char
     * of the current field, so look for whitespace.
     * Stop at the end of the string as well as at the barrier: the
     * caller walks a fixed sequence of fields, and a short or truncated
     * line runs out of them before we run out of calls.
     */
    while ('\0' != *ptr && !isspace((unsigned char) *ptr) && i < barrier) {
        ptr++; /* step over the current char */
        i++;
    }

    /* now look for the next field */
    while ('\0' != *ptr && isspace((unsigned char) *ptr) && i < barrier) {
        ptr++;
        i++;
    }

    return ptr;
}

/* Decide whether a /proc/diskstats device name refers to a physical
 * disk we should report. The kernel lists many virtual devices (loop,
 * ram, dm-*, md*, etc.) that we do not want; restrict to the known
 * block-device driver name prefixes. Partitions (e.g. "sda1",
 * "nvme0n1p1") share these prefixes and so are reported as well, which
 * matches the historical behavior of this reader. */
static bool is_disk_device(const char *name)
{
    static const char *const prefixes[] = {
        "sd",     /* SCSI / SATA / USB block devices */
        "hd",     /* legacy IDE */
        "vd",     /* virtio */
        "xvd",    /* Xen virtual */
        "nvme",   /* NVMe */
        "mmcblk", /* eMMC / SD card */
        NULL
    };
    size_t i;

    for (i = 0; NULL != prefixes[i]; i++) {
        if (0 == strncmp(name, prefixes[i], strlen(prefixes[i]))) {
            return true;
        }
    }
    return false;
}

static float convert_value(char *value)
{
    char *ptr;
    float fval;

    /* compute base value */
    fval = (float) strtoul(value, &ptr, 10);
    /* get the unit multiplier */
    if (NULL != ptr && NULL != strstr(ptr, "kB")) {
        fval /= 1024.0;
    }
    return fval;
}

/* Open /proc/<pid> as a directory, if the process there belongs to
 * owner ((uid_t) -1: anyone). We read with our own privilege, so the
 * owner check is what keeps a sample to the process it is meant to be -
 * a pid the host recorded outlives its process and is reused. Everything
 * read afterwards is read relative to this descriptor, which keeps naming
 * the process that was checked: if it exits, the reads fail rather than
 * reaching whatever takes the pid next. The directory's owner is the
 * process's effective uid (root for a process that is not dumpable).
 * Returns -1 when there is no such process of owner's. */
static int open_proc(pid_t pid, uid_t owner)
{
    char path[64];
    struct stat st;
    int dirfd;

    if (0 >= pid ||
        sizeof(path) <= (size_t) pmix_snprintf(path, sizeof(path), "/proc/%d", (int) pid)) {
        return -1;
    }
    dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (0 > dirfd) {
        return -1;
    }
    if (0 != fstat(dirfd, &st) || ((uid_t) -1 != owner && st.st_uid != owner)) {
        pmix_output_verbose(5, pmix_pstat_base_framework.framework_output,
                            "pstat: pid %d is not a process of uid %lu - not sampled",
                            (int) pid, (unsigned long) owner);
        close(dirfd);
        return -1;
    }
    return dirfd;
}

/* one of the process's files, opened relative to its /proc directory */
static FILE *open_proc_file(int dirfd, const char *name)
{
    int fd;
    FILE *fp;

    fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC);
    if (0 > fd) {
        return NULL;
    }
    fp = fdopen(fd, "r");
    if (NULL == fp) {
        close(fd);
    }
    return fp;
}

static pmix_status_t proc_stat_at(void *answer, pmix_pstat_op_t *op,
                                  const pmix_pstat_target_t *tgt, pid_t pid, int dirfd);

static pmix_status_t proc_stat(void *answer, pmix_pstat_op_t *op,
                               const pmix_pstat_target_t *tgt, pid_t pid)
{
    pmix_status_t rc;
    int dirfd;

    dirfd = open_proc(pid, tgt->owner);
    if (0 > dirfd) {
        /* gone, or not the owner's - our caller skips it, as it does a
         * process that exited while a monitor was running */
        return PMIX_ERR_NOT_FOUND;
    }
    rc = proc_stat_at(answer, op, tgt, pid, dirfd);
    close(dirfd);
    return rc;
}

static pmix_status_t proc_stat_at(void *answer, pmix_pstat_op_t *op,
                                  const pmix_pstat_target_t *tgt, pid_t pid, int dirfd)
{
    pmix_procstats_t *pst = &op->pstats;
    char line[PMIX_STAT_MAX_LENGTH];
    pmix_proc_t proc;
    pmix_status_t rc;
    char data[4096], state[2];
    int fd;
    int32_t i32;
    char *ptr, *eptr;
    int len;
    unsigned long long itime;
    float fval;
    double dtime;
    uint16_t u16;
    FILE *fp;
    char *dptr, *value;
    void *cache;
    struct timeval evtime;
    time_t sample_time;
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

    /* the process's stat file */
    if (0 > (fd = openat(dirfd, "stat", O_RDONLY | O_CLOEXEC))) {
        /* can't access this file - most likely, this means we
         * aren't really on a supported system, or the proc no
         * longer exists. Report it as "not found" rather than a
         * hard error: a client that exits while a monitor is running
         * is routine, and our caller skips such a peer instead of
         * abandoning the entire sample.
         */
        PMIx_Info_list_release(cache);
        return PMIX_ERR_NOT_FOUND;
    }

    /* absorb all of the file's contents in one gulp - we'll process
     * it once it is in memory for speed
     */
    memset(data, 0, sizeof(data));
    len = read(fd, data, sizeof(data) - 1);
    if (len < 0) {
        /* This shouldn't happen! */
        close(fd);
        PMIx_Info_list_release(cache);
        return PMIX_ERROR;
    }
    close(fd);

    /* terminate what we read */
    data[len] = '\0';

    /* the stat file consists of a single line in a carefully formatted
     * form. Parse it field by field as per proc(3) to get the ones we want
     */

    /* the cmd is surrounded by parentheses - find the start */
    if (NULL == (ptr = strchr(data, '('))) {
        /* no cmd => something wrong with data, return error */
        PMIx_Info_list_release(cache);
        return PMIX_ERR_BAD_PARAM;
    }
    /* step over the paren */
    ptr++;

    /* find the ending paren - the last one, since the command name is
     * the process's own to choose and may contain one itself */
    if (NULL == (eptr = strrchr(ptr, ')'))) {
        /* no end to cmd => something wrong with data, return error */
        PMIx_Info_list_release(cache);
        return PMIX_ERR_BAD_PARAM;
    }

    /* save the cmd name, up to the limit of the array */
    *eptr = '\0';
    if (pst->cmdline) {
        rc = PMIx_Info_list_add(cache, PMIX_CMD_LINE, ptr, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    *eptr = ')';

    /* move to the next field in the data */
    ptr = next_field(eptr, len);

    /* next is the process state - a single character */
    state[0] = *ptr;
    state[1] = '\0';
    if (pst->state) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_OS_STATE, state, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    /* move to next field */
    ptr = next_field(ptr, len);

    /* skip fields until we get to the times */
    ptr = next_field(ptr, len); /* ppid */
    ptr = next_field(ptr, len); /* pgrp */
    ptr = next_field(ptr, len); /* session */
    ptr = next_field(ptr, len); /* tty_nr */
    ptr = next_field(ptr, len); /* tpgid */
    ptr = next_field(ptr, len); /* flags */
    ptr = next_field(ptr, len); /* minflt */
    ptr = next_field(ptr, len); /* cminflt */
    ptr = next_field(ptr, len); /* majflt */
    ptr = next_field(ptr, len); /* cmajflt */

    /* grab the process time usage fields */
    /* the kernel prints utime and stime as unsigned long long, and a
     * many-threaded process on a large node accumulates far more than
     * 2^31 jiffies of CPU time - parse and accumulate them at that width
     * so the reported time does not wrap around into nonsense */
    itime = strtoull(ptr, &ptr, 10);  /* utime */
    itime += strtoull(ptr, &ptr, 10); /* add the stime */
    /* convert to time in seconds */
    dtime = (double) itime / (double) HZ;
    /* tv_sec is a time_t - narrowing it through int would put a ceiling
     * of 68 CPU-years on the answer, which the 64-bit jiffie count above
     * can now exceed on a large many-threaded process */
    evtime.tv_sec = (time_t) dtime;
    evtime.tv_usec = (suseconds_t) (1000000.0 * (dtime - (double) evtime.tv_sec));
    if (pst->time) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_TIME, (void*)&evtime, PMIX_TIMEVAL);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    /* move to next field */
    ptr = next_field(ptr, len);

    /* skip fields until we get to priority */
    ptr = next_field(ptr, len); /* cutime */
    ptr = next_field(ptr, len); /* cstime */

    /* save the priority */
    i32 = strtol(ptr, &ptr, 10);
    if (pst->pri) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_PRIORITY, &i32, PMIX_INT32);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    /* move to next field */
    ptr = next_field(ptr, len);

    /* skip nice */
    ptr = next_field(ptr, len);

    /* get number of threads */
    u16 = strtoul(ptr, &ptr, 10);
    if (pst->nthreads) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_NUM_THREADS, &u16, PMIX_UINT16);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    /* move to next field */
    ptr = next_field(ptr, len);

    /* skip fields until we get to processor id */
    ptr = next_field(ptr, len); /* itrealvalue */
    ptr = next_field(ptr, len); /* starttime */
    ptr = next_field(ptr, len); /* vsize */
    ptr = next_field(ptr, len); /* rss */
    ptr = next_field(ptr, len); /* rss limit */
    ptr = next_field(ptr, len); /* startcode */
    ptr = next_field(ptr, len); /* endcode */
    ptr = next_field(ptr, len); /* startstack */
    ptr = next_field(ptr, len); /* kstkesp */
    ptr = next_field(ptr, len); /* kstkeip */
    ptr = next_field(ptr, len); /* signal */
    ptr = next_field(ptr, len); /* blocked */
    ptr = next_field(ptr, len); /* sigignore */
    ptr = next_field(ptr, len); /* sigcatch */
    ptr = next_field(ptr, len); /* wchan */
    ptr = next_field(ptr, len); /* nswap */
    ptr = next_field(ptr, len); /* cnswap */
    ptr = next_field(ptr, len); /* exit_signal */

    /* finally - get the processor */
    u16 = strtol(ptr, NULL, 10);
    if (pst->cpu) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_CPU, &u16, PMIX_UINT16);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            return rc;
        }
    }
    /* that's all we care about from this data - ignore the rest */

    /* now the status file */
    memset(data, 0, sizeof(data));
    if (NULL == (fp = open_proc_file(dirfd, "status"))) {
        /* ignore this */
        goto complete;
    }

    /* parse it according to proc(3) */
    while (NULL != (dptr = local_getline(fp, line))) {
        if (NULL == (value = local_stripper(dptr))) {
            /* cannot process */
            continue;
        }
        /* look for VmPeak */
        if (0 == strncmp(dptr, "VmPeak", strlen("VmPeak"))) {
            if (pst->pkvsize) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(cache, PMIX_PROC_PEAK_VSIZE, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    PMIx_Info_list_release(cache);
                    fclose(fp);
                    return rc;
                }
            }
        } else if (0 == strncmp(dptr, "VmSize", strlen("VmSize"))) {
            if (pst->vsize) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(cache, PMIX_PROC_VSIZE, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    PMIx_Info_list_release(cache);
                    fclose(fp);
                    return rc;
                }
            }
        } else if (0 == strncmp(dptr, "VmRSS", strlen("VmRSS"))) {
            if (pst->rss) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(cache, PMIX_PROC_RSS, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    PMIx_Info_list_release(cache);
                    fclose(fp);
                    return rc;
                }
            }
        }
    }
    fclose(fp);

    /* the smaps file is slow to read, so only for what comes from it */
    if (!pst->pss) {
        goto complete;
    }
    memset(data, 0, sizeof(data));
    if (NULL == (fp = open_proc_file(dirfd, "smaps"))) {
        /* ignore this */
        goto complete;
    }

    /* parse it to find the "Pss" lines - and only those, as "Pss_Anon" and
     * others like it are parts of the same number */
    fval = 0.0;
    while (NULL != (dptr = local_getline(fp, line))) {
        if (NULL == (value = local_stripper(dptr))) {
            /* cannot process */
            continue;
        }
        /* look for Pss */
        if (0 == strcmp(dptr, "Pss")) {
            fval += convert_value(value);
        }
    }
    if (0.0 < fval) {
        rc = PMIx_Info_list_add(cache, PMIX_PROC_PSS, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            fclose(fp);
            return rc;
        }
    }
    fclose(fp);

complete:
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
    /* the add deep-copies the array into the list, so the one we just
     * built is still ours to release */
    PMIX_DATA_ARRAY_DESTRUCT(&darray);

    return rc;
}

static pmix_status_t disk_stat(void *answer,
                               char **disks,
                               pmix_dkstats_t *dkst)
{
    char line[PMIX_STAT_MAX_LENGTH];
    FILE *fp;
    char *dptr;
    char **fields = NULL;
    void *cache;
    bool takeit;
    uint64_t u64;
    pmix_data_array_t darray;
    time_t sample_time;
    pmix_status_t rc;

    /* look for the diskstats file */
    if (NULL == (fp = fopen("/proc/diskstats", "r"))) {
        /* not an error if we don't find this one as it
         * isn't critical
         */
        return PMIX_ERR_NOT_FOUND;
    }

    /* read the file one line at a time */
    while (NULL != (dptr = local_getline(fp, line))) {
        /* parse to extract the fields */
        fields = NULL;
        local_getfields(dptr, &fields);
        if (NULL == fields) {
            continue;
        }
        /* we index fixed columns up through fields[13], so require at
         * least 14 fields; modern kernels append discard/flush columns
         * that we simply ignore */
        if (14 > PMIx_Argv_count(fields)) {
            PMIx_Argv_free(fields);
            continue;
        }
        // see if this is a disk they want
        if (NULL == disks) {
            /* no specific disks named - report every device that looks
             * like a physical disk (sd*, nvme*, vd*, ...) */
            takeit = is_disk_device(fields[2]);
        } else {
            takeit = (0 <= PMIx_Argv_idx(disks, fields[2]));
        }
        if (!takeit) {
            PMIx_Argv_free(fields);
            continue;
        }
        time(&sample_time);

        /* take the fields of interest */
        cache = PMIx_Info_list_start();
        // start with the diskID
        rc = PMIx_Info_list_add(cache, PMIX_DISK_ID, fields[2], PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            PMIx_Argv_free(fields);
            fclose(fp);
            return rc;
        }
        if (dkst->rdcompleted) {
            u64 = strtoull(fields[3], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_COMPLETED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->rdmerged) {
            u64 = strtoull(fields[4], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_MERGED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->rdsectors) {
            u64 = strtoull(fields[5], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_SECTORS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->rdms) {
            u64 = strtoull(fields[6], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_READ_MILLISEC, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }

        if (dkst->wrtcompleted) {
            u64 = strtoull(fields[7], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_COMPLETED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->wrtmerged) {
            u64 = strtoull(fields[8], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_MERGED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->wrtsectors) {
            u64 = strtoull(fields[9], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_SECTORS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->wrtms) {
            u64 = strtoull(fields[10], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_WRITE_MILLISEC, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }

        if (dkst->ioprog) {
            u64 = strtoull(fields[11], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_IO_IN_PROGRESS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->ioms) {
            u64 = strtoull(fields[12], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_IO_MILLISEC, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (dkst->ioweight) {
            u64 = strtoull(fields[13], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_DISK_IO_WEIGHTED, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }

        // record the sample time
        rc = PMIx_Info_list_add(cache, PMIX_DISK_SAMPLE_TIME, &sample_time, PMIX_TIME);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            PMIx_Argv_free(fields);
            fclose(fp);
            return rc;
        }

        // add this to the final answer
        rc = PMIx_Info_list_convert(cache, &darray);
        PMIx_Info_list_release(cache);
        PMIx_Argv_free(fields);
        if (PMIX_SUCCESS != rc) {
            /* the conversion creates its array before filling it, so a
             * failure partway still leaves one here to release */
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            fclose(fp);
            return rc;
        }
        rc = PMIx_Info_list_add(answer, PMIX_DISK_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
        /* the add deep-copies the array - release our copy */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        if (PMIX_SUCCESS != rc) {
            fclose(fp);
            return rc;
        }
    }
    fclose(fp);
    return PMIX_SUCCESS;
}

static pmix_status_t net_stat(void *answer, char**nets,
                              pmix_netstats_t *netst)
{
    char line[PMIX_STAT_MAX_LENGTH];
    FILE *fp;
    char *dptr, *ptr;
    char **fields;
    void *cache;
    bool takeit;
    uint64_t u64;
    pmix_data_array_t darray;
    time_t sample_time;
    pmix_status_t rc;

    /* look for the netstats file */
    if (NULL == (fp = fopen("/proc/net/dev", "r"))) {
        /* not an error if we don't find this one as it
         * isn't critical
         */
        return PMIX_ERR_NOT_FOUND;
    }

    /* skip the first two lines as they are headers */
    local_getline(fp, line);
    local_getline(fp, line);

    /* read the file one line at a time */
    while (NULL != (dptr = local_getline(fp, line))) {
        /* the interface is at the start of the line */
        if (NULL == (ptr = strchr(dptr, ':'))) {
            continue;
        }
        *ptr = '\0';
        ptr++;
        /* parse to extract the fields */
        fields = NULL;
        local_getfields(ptr, &fields);
        if (NULL == fields) {
            continue;
        }
        /* we index fixed columns up through fields[10], so require at
         * least 11 fields; /proc/net/dev supplies 16 per interface and we
         * simply ignore the extras */
        if (11 > PMIx_Argv_count(fields)) {
            PMIx_Argv_free(fields);
            continue;
        }
        // see if this is a network they want
        if (NULL == nets) {
            takeit = true;
        } else {
            takeit = (0 <= PMIx_Argv_idx(nets, dptr));
        }
        if (!takeit) {
            PMIx_Argv_free(fields);
            continue;
        }
        time(&sample_time);

        /* take the fields of interest */
        cache = PMIx_Info_list_start();
        // start with the network ID
        rc = PMIx_Info_list_add(cache, PMIX_NETWORK_ID, dptr, PMIX_STRING);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            PMIx_Argv_free(fields);
            fclose(fp);
            return rc;
        }

        if (netst->rcvdb) {
            u64 = strtoull(fields[0], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_NET_RECVD_BYTES, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (netst->rcvdp) {
            u64 = strtoull(fields[1], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_NET_RECVD_PCKTS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (netst->rcvde) {
            u64 = strtoull(fields[2], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_NET_RECVD_ERRS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }

        if (netst->sntb) {
            u64 = strtoull(fields[8], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_NET_SENT_BYTES, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (netst->sntp) {
            u64 = strtoull(fields[9], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_NET_SENT_PCKTS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }
        if (netst->snte) {
            u64 = strtoull(fields[10], NULL, 10);
            rc = PMIx_Info_list_add(cache, PMIX_NET_SENT_ERRS, &u64, PMIX_UINT64);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_list_release(cache);
                PMIx_Argv_free(fields);
                fclose(fp);
                return rc;
            }
        }

        // record the sample time
        rc = PMIx_Info_list_add(cache, PMIX_NET_SAMPLE_TIME, &sample_time, PMIX_TIME);
        if (PMIX_SUCCESS != rc) {
            PMIx_Info_list_release(cache);
            PMIx_Argv_free(fields);
            fclose(fp);
            return rc;
        }
        // add this to the final answer
        rc = PMIx_Info_list_convert(cache, &darray);
        PMIx_Info_list_release(cache);
        PMIx_Argv_free(fields);
        if (PMIX_SUCCESS != rc) {
            /* the conversion creates its array before filling it, so a
             * failure partway still leaves one here to release */
            PMIX_DATA_ARRAY_DESTRUCT(&darray);
            fclose(fp);
            return rc;
        }

        rc = PMIx_Info_list_add(answer, PMIX_NETWORK_RESOURCE_USAGE, &darray, PMIX_DATA_ARRAY);
        /* the add deep-copies the array - release our copy */
        PMIX_DATA_ARRAY_DESTRUCT(&darray);
        if (PMIX_SUCCESS != rc) {
            fclose(fp);
            return rc;
        }
    }
    fclose(fp);
    return PMIX_SUCCESS;
}

static pmix_status_t node_stat(void *ilist, pmix_ndstats_t *ndst)
{
    char line[PMIX_STAT_MAX_LENGTH];
    int fd;
    FILE *fp;
    char data[4096], *ptr, *value, *dptr, *eptr;
    int len;
    float fval;
    pmix_status_t rc;
    time_t sample_time;

    time(&sample_time);

    /* get the loadavg data */
    if (0 > (fd = open("/proc/loadavg", O_RDONLY))) {
        /* not an error if we don't find this one as it
         * isn't critical
         */
        return PMIX_ERR_NOT_FOUND;
    }

    /* absorb all of the file's contents in one gulp - we'll process
     * it once it is in memory for speed
     */
    memset(data, 0, sizeof(data));
    len = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (len < 0) {
        return PMIX_ERR_FILE_READ_FAILURE;
    }

    /* terminate what we read */
    data[len] = '\0';

    /* we only care about the first three numbers */
    fval = strtof(data, &ptr);
    if (ndst->la) {
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_LOAD_AVG, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    fval = strtof(ptr, &eptr);
    if (ndst->la5) {
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_LOAD_AVG5, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }
    fval = strtof(eptr, NULL);
    if (ndst->la15) {
        rc = PMIx_Info_list_add(ilist, PMIX_NODE_LOAD_AVG15, &fval, PMIX_FLOAT);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
    }

    /* see if we can open the meminfo file */
    if (NULL == (fp = fopen("/proc/meminfo", "r"))) {
        /* ignore this */
        return PMIX_ERR_NOT_FOUND;
    }

    /* read the file one line at a time */
    while (NULL != (dptr = local_getline(fp, line))) {
        if (NULL == (value = local_stripper(dptr))) {
            /* cannot process */
            continue;
        }
        if (0 == strcmp(dptr, "MemTotal")) {
            if (ndst->mtot) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_TOTAL, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "MemFree")) {
            if (ndst->mfree) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_FREE, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "Buffers")) {
            if (ndst->mbuf) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_BUFFERS, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "Cached")) {
            if (ndst->mcached) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_CACHED, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "SwapCached")) {
            if (ndst->mswapcached) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_SWAP_CACHED, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "SwapTotal")) {
            if (ndst->mswaptot) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_SWAP_TOTAL, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "SwapFree")) {
            if (ndst->mswapfree) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_SWAP_FREE, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }

        } else if (0 == strcmp(dptr, "Mapped")) {
            if (ndst->mmap) {
                fval = convert_value(value);
                rc = PMIx_Info_list_add(ilist, PMIX_NODE_MEM_MAPPED, &fval, PMIX_FLOAT);
                if (PMIX_SUCCESS != rc) {
                    fclose(fp);
                    return rc;
                }
            }
        }
    }
    fclose(fp);

    rc = PMIx_Info_list_add(ilist, PMIX_NODE_SAMPLE_TIME, &sample_time, PMIX_TIME);
    return rc;
}

/* input is the caller's, PMIX_STAT_MAX_LENGTH bytes: samples for several
 * users can be taken at the same time, so the line read cannot live in
 * shared storage */
static char *local_getline(FILE *fp, char *input)
{
    char *ptr;
    size_t len;

    if (NULL == fgets(input, PMIX_STAT_MAX_LENGTH, fp)) {
        return NULL;
    }

    /* remove the newline - but only if there is one. A line longer than
     * our buffer comes back without it, and chopping the last character
     * unconditionally would eat a character of real data (and step in
     * front of the buffer for a zero-length result) */
    len = strlen(input);
    if (0 < len && '\n' == input[len - 1]) {
        input[len - 1] = '\0';
    }

    /* strip leading white space, stopping at the end of the line: a line
     * holding no alphanumeric at all would otherwise walk off the end of
     * the buffer looking for one */
    ptr = input;
    while ('\0' != *ptr && !isalnum((unsigned char) *ptr)) {
        ptr++;
    }

    return ptr;
}

static char *local_stripper(char *data)
{
    char *ptr, *end;

    /* find the colon that separates the key from its value */
    if (NULL == (end = strchr(data, ':'))) {
        return NULL;
    }
    ptr = end + 1;

    /* working backwards from the colon, terminate the key just after its
     * last alphanumeric. Test the character in front of "end" rather than
     * stepping onto it first, so a line that opens with the colon stops
     * at the start of the string instead of reading in front of it */
    while (end != data && !isalnum((unsigned char) end[-1])) {
        --end;
    }
    *end = '\0';

    /* now skip forward to the start of the value, stopping at the end of
     * the line: a key with an empty value would otherwise run past the
     * terminator looking for one */
    while ('\0' != *ptr && !isalnum((unsigned char) *ptr)) {
        ++ptr;
    }
    return ptr;
}

static void local_getfields(char *dptr, char ***fields)
{
    char *ptr, *end;

    /* set default */
    *fields = NULL;

    /* find the beginning */
    ptr = dptr;
    while ('\0' != *ptr && !isalnum((unsigned char) *ptr)) {
        ptr++;
    }
    if ('\0' == *ptr) {
        return;
    }

    /* working from this point, find the end of each
     * alphanumeric field and store it on the stack.
     * Then shift across the white space to the start
     * of the next one
     */
    end = ptr; /* ptr points to an alnum */
    end++;     /* look at next character */
    while ('\0' != *end) {
        /* find the end of this alpha string */
        while ('\0' != *end && isalnum((unsigned char) *end)) {
            end++;
        }
        if ('\0' == *end) {
            /* the line ends with this field - it is the hanging one
             * stored below, and stepping past the terminator here would
             * read beyond the line */
            break;
        }
        /* terminate it */
        *end = '\0';
        /* store it in the field list */
        PMIx_Argv_append_nosize(fields, ptr);
        /* step across any white space */
        end++;
        while ('\0' != *end && !isalnum((unsigned char) *end)) {
            end++;
        }
        if ('\0' == *end) {
            ptr = NULL;
            break;
        }
        ptr = end;
        end++;
    }
    if (NULL != ptr) {
        /* have a hanging field */
        PMIx_Argv_append_nosize(fields, ptr);
    }
}
