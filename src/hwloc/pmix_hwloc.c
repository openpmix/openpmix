/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2015-2020 Intel, Inc.  All rights reserved.
 * Copyright (c) 2016      Mellanox Technologies, Inc.
 *                         All rights reserved.
 * Copyright (c) 2018      Research Organization for Information Science
 *                         and Technology (RIST).  All rights reserved.
 * Copyright (c) 2021-2026 Nanook Consulting  All rights reserved.
 * Copyright (c) 2022      Triad National Security, LLC. All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

#include "src/include/pmix_config.h"

#include <string.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#ifdef HAVE_SYS_TYPES_H
#    include <sys/types.h>
#endif
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif
#ifdef HAVE_FCNTL_H
#    include <fcntl.h>
#endif
#ifdef HAVE_SYS_UTSNAME_H
#    include <sys/utsname.h>
#endif
#include <time.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

#include <hwloc.h>

#include "src/class/pmix_list.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/pnet/pnet.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_error.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_name_fns.h"
#include "src/util/pmix_os_dirpath.h"
#include "src/util/pmix_path.h"
#include "src/util/pmix_printf.h"
#include "src/util/pmix_random_bytes.h"
#include "src/util/pmix_show_help.h"
#include "src/util/pmix_vmem.h"

#include "pmix_common.h"

#include "pmix_hwloc.h"
#include <hwloc/shmem.h>

static char *vmhole = "biggest";
static pmix_vmem_hole_kind_t hole_kind = VMEM_HOLE_BIGGEST;
static char *topo_file = NULL;
static char *testcpuset = NULL;
static int pmix_hwloc_output = -1;
static int pmix_hwloc_verbose = 0;
static unsigned long max_cpu_index = 65535;

static size_t shmemsize = 0;
static size_t shmemaddr;
static char *shmemfile = NULL;
static int shmemfd = -1;
/* the directory the topology file was created in, and its name there,
 * so it is checked and removed relative to that directory */
static int shmemdirfd = -1;
static char shmemname[64];
static bool space_available = false;
static uint64_t amount_space_avail = 0;
/* the acquisition latch - see pmix_hwloc_setup_topology */
static bool setup_done = false;
static pmix_status_t setup_result = PMIX_SUCCESS;
/* the cached topology pmix_hwloc_finalize last released - see
 * pmix_hwloc_topology_is_lent. Kept as an integer because it is only ever
 * compared, never followed. */
static uintptr_t released_topology = 0;

/* Source string reported for a topology handed back by
 * pmix_hwloc_load_topology when the caller did not request a specific
 * source. It has static storage duration, so the caller must treat it as
 * read-only and must NOT free it - and pmix_hwloc_destruct_topology
 * recognizes it and does not either. A source the caller DID provide
 * remains theirs to free. We never assign this to our own cached topology,
 * whose source is heap-allocated and released when the library
 * finalizes. */
const char pmix_hwloc_load_source[] = "hwloc:" HWLOC_VERSION;

static int enough_space(const char *dir, size_t space_req, uint64_t *space_avail,
                        bool *result);
static pmix_status_t create_shmem_file(void);
static bool shmem_file_is_ours(void);
static void shmem_file_discard(void);
static pmix_status_t load_xml(char *xml);
static char *popstr(pmix_cb_t *cb);
static size_t popsize(pmix_cb_t *cb);
static void print_maps(void);
static pmix_topology_t *popptr(pmix_cb_t *cb);
static int get_locality_string_by_depth(int d, hwloc_cpuset_t cpuset, hwloc_cpuset_t result);
static int set_flags(hwloc_topology_t topo, unsigned int flags);

pmix_status_t pmix_hwloc_register(void)
{
    (void) pmix_mca_base_var_register("pmix", "pmix", "hwloc", "verbose",
                                      "Verbosity for HWLOC operations",
                                      PMIX_MCA_BASE_VAR_TYPE_INT,
                                      &pmix_hwloc_verbose);
    if (0 < pmix_hwloc_verbose) {
        /* set default output */
        pmix_hwloc_output = pmix_output_open(NULL);
        pmix_output_set_verbosity(pmix_hwloc_output, pmix_hwloc_verbose);
    }

    vmhole = "biggest";
    (void) pmix_mca_base_var_register("pmix", "pmix", "hwloc", "hole_kind",
                                      "Kind of VM hole to identify - none, begin, biggest, libs, heap, stack (default=biggest)",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING, &vmhole);
    if (0 == strcasecmp(vmhole, "none")) {
        hole_kind = VMEM_HOLE_NONE;
    } else if (0 == strcasecmp(vmhole, "begin")) {
        hole_kind = VMEM_HOLE_BEGIN;
    } else if (0 == strcasecmp(vmhole, "biggest")) {
        hole_kind = VMEM_HOLE_BIGGEST;
    } else if (0 == strcasecmp(vmhole, "libs")) {
        hole_kind = VMEM_HOLE_IN_LIBS;
    } else if (0 == strcasecmp(vmhole, "heap")) {
        hole_kind = VMEM_HOLE_AFTER_HEAP;
    } else if (0 == strcasecmp(vmhole, "stack")) {
        hole_kind = VMEM_HOLE_BEFORE_STACK;
    } else {
        pmix_output(0, "INVALID VM HOLE TYPE");
        return PMIX_ERROR;
    }

    (void) pmix_mca_base_var_register("pmix", "pmix", "hwloc", "topo_file",
                                      "Topology file to use instead of discovering it (mostly for testing purposes)",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING, &topo_file);

    (void) pmix_mca_base_var_register("pmix", "pmix", "hwloc", "test_cpuset",
                                      "Cpuset for testing purposes",
                                      PMIX_MCA_BASE_VAR_TYPE_STRING,
                                      &testcpuset);

    (void) pmix_mca_base_var_register("pmix", "pmix", "hwloc", "max_cpu_index",
                                      "Largest processor index accepted in a cpuset list or a received "
                                      "topology, and one less than the most processors a list may name "
                                      "in all (default: 65535)",
                                      PMIX_MCA_BASE_VAR_TYPE_UNSIGNED_LONG,
                                      &max_cpu_index);

    return PMIX_SUCCESS;
}

/* A name that is already there is never taken over - see
 * create_shmem_file() */
static bool never_reclaim(const char *name, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(name, cbdata);
    return false;
}

/* Give the file len bytes of storage now. hwloc sizes the file and then
 * writes it through a shared mapping, and a page the filesystem has no
 * room for when it is first written is a SIGBUS in that write, not an
 * error: a filesystem filled meanwhile - the free-space check is done
 * before the file exists - would end the server. 0, or -1 with errno */
static int reserve_blocks(int fd, size_t len, const char **what)
{
    static const char zeros[4096] = {0};
    size_t done = 0;
    ssize_t nb;

#if defined(HAVE_POSIX_FALLOCATE)
    int rc;

    *what = "posix_fallocate(3)";
    do {
        rc = posix_fallocate(fd, 0, (off_t) len);
    } while (EINTR == rc);
    if (0 == rc) {
        return 0;
    }
    if (EINVAL != rc && EOPNOTSUPP != rc) {
        errno = rc;
        return -1;
    }
    /* a filesystem that cannot allocate ahead: write the blocks instead */
#endif
    *what = "pwrite(2)";
    while (done < len) {
        const size_t want = (len - done < sizeof(zeros)) ? len - done : sizeof(zeros);

        nb = pwrite(fd, zeros, want, (off_t) done);
        if (0 > nb && EINTR == errno) {
            continue;
        }
        if (0 >= nb) {
            if (0 == nb) {
                errno = ENOSPC;
            }
            return -1;
        }
        done += (size_t) nb;
    }
    return 0;
}

/* Create the topology file, in the server's session tmpdir, under a name
 * of this server's own, and give it its storage. On success shmemdirfd,
 * shmemfd, shmemname and shmemfile are all set; on failure whatever was
 * set is for shmem_file_discard() to undo */
static pmix_status_t create_shmem_file(void)
{
    uint64_t r;
    int attempt, err;
    const char *what = NULL;

    shmemdirfd = pmix_os_dirpath_open_dir(pmix_server_globals.tmpdir);
    if (0 > shmemdirfd) {
        err = errno;
        if (1 < pmix_output_get_verbosity(pmix_hwloc_output)) {
            pmix_show_help("help-ploc.txt", "sys call fail", true, pmix_globals.hostname,
                           "open(2)", strerror(err), err);
        }
        return PMIX_ERR_FILE_OPEN_FAILURE;
    }
    /* A name no other server uses, so servers sharing a tmpdir each keep
     * a file of their own. One that is already there - left by an earlier
     * process of the same pid, or made by someone else - is never removed
     * or opened: another name is tried. The create is exclusive and does
     * not follow a link at the name */
    for (attempt = 0; attempt < 8; attempt++) {
        if (PMIX_SUCCESS != pmix_util_random_bytes(&r, sizeof(r))) {
            shmemname[0] = '\0';
            if (1 < pmix_output_get_verbosity(pmix_hwloc_output)) {
                pmix_show_help("help-ploc.txt", "sys call fail", true, pmix_globals.hostname,
                               "pmix_util_random_bytes", "no random bytes for a name", 0);
            }
            return PMIX_ERR_FILE_OPEN_FAILURE;
        }
        (void) snprintf(shmemname, sizeof(shmemname), "hwloc.%lu.%016" PRIx64 ".sm",
                        (unsigned long) getpid(), r);
        shmemfd = pmix_os_dirpath_create_file_at(shmemdirfd, shmemname, O_RDWR, 0600,
                                                 never_reclaim, NULL);
        if (0 <= shmemfd || EEXIST != errno) {
            break;
        }
    }
    if (0 > shmemfd) {
        err = errno;
        shmemname[0] = '\0';
        if (1 < pmix_output_get_verbosity(pmix_hwloc_output)) {
            pmix_show_help("help-ploc.txt", "sys call fail", true, pmix_globals.hostname,
                           "open(2)", strerror(err), err);
        }
        return PMIX_ERR_FILE_OPEN_FAILURE;
    }
    if (0 > pmix_asprintf(&shmemfile, "%s/%s", pmix_server_globals.tmpdir, shmemname)) {
        shmemfile = NULL;
        return PMIX_ERR_NOMEM;
    }
    if (0 != reserve_blocks(shmemfd, shmemsize, &what)) {
        err = errno;
        if (1 < pmix_output_get_verbosity(pmix_hwloc_output)) {
            pmix_show_help("help-ploc.txt", "sys call fail", true, pmix_globals.hostname,
                           what, strerror(err), err);
        }
        return PMIX_ERR_OUT_OF_RESOURCE;
    }
    return PMIX_SUCCESS;
}

/* Does the topology file's name still lead to the file this server
 * created? The directory may be a job user's, who can rename and replace
 * what is in it */
static bool shmem_file_is_ours(void)
{
    struct stat named, held;

    if ('\0' == shmemname[0] || 0 > shmemdirfd || 0 > shmemfd) {
        return false;
    }
    if (0 != fstatat(shmemdirfd, shmemname, &named, AT_SYMLINK_NOFOLLOW) ||
        0 != fstat(shmemfd, &held)) {
        return false;
    }
    return named.st_dev == held.st_dev && named.st_ino == held.st_ino;
}

/* Let go of the topology file: remove it if its name still leads to it -
 * whatever else is at the name is left alone - and close and forget
 * everything about it */
static void shmem_file_discard(void)
{
    if (shmem_file_is_ours()) {
        (void) unlinkat(shmemdirfd, shmemname, 0);
    }
    shmemname[0] = '\0';
    if (NULL != shmemfile) {
        free(shmemfile);
        shmemfile = NULL;
    }
    if (0 <= shmemfd) {
        close(shmemfd);
        shmemfd = -1;
    }
    if (0 <= shmemdirfd) {
        close(shmemdirfd);
        shmemdirfd = -1;
    }
}

void pmix_hwloc_finalize(void)
{
    /* Reclaim the shmem segment we created, if we created one. This is NOT
     * gated on a "did we adopt a shmem topology" flag, as it once was. That
     * flag was set only on the ADOPT path (the client), and a client never
     * sets shmemfile or shmemfd; the process that owns those two is the server
     * that WROTE the segment in setup_topology, and it never took the adopt
     * path. Gating on the flag therefore made this cleanup unreachable for the
     * only process it applies to, leaking the descriptor and the path string
     * and relying entirely on session-dir teardown to remove the file. Do it
     * unconditionally, and do it before the early-out below so it also runs
     * when the topology itself is externally owned. */
    shmem_file_discard();
    shmemsize = 0;

    /* A topology the host handed us is the host's to destroy, but the
     * cache still has to be emptied. Left in place, the next cycle's
     * acquisition finds a pointer it did not set and adopts it as though
     * it were current - after the host has been free to destroy it. The
     * source is always ours: setup_topology strdup's it on both of the
     * external arms. */
    if (NULL != pmix_globals.topology.topology) {
        /* a caller may still hold this pointer from PMIx_Load_topology
         * and destruct its handle after we are gone - see
         * pmix_hwloc_topology_is_lent */
        released_topology = (uintptr_t) pmix_globals.topology.topology;
        if (!pmix_globals.external_topology) {
            hwloc_topology_destroy(pmix_globals.topology.topology);
        }
        pmix_globals.topology.topology = NULL;
    }
    if (NULL != pmix_globals.topology.source) {
        free(pmix_globals.topology.source);
        pmix_globals.topology.source = NULL;
    }

    /* the cache is empty again, so the next cycle has to acquire it again */
    setup_done = false;
    setup_result = PMIX_SUCCESS;
    return;
}

/* PMIx_Load_topology hands the caller the cached topology itself, not a
 * copy, and its man page tells the caller not to destruct it. Callers have
 * done so anyway, and until the cache was destroyed at finalize that was
 * harmless - so released binaries depend on it, and a destruct of such a
 * handle has to clear the handle and leave the topology alone.
 *
 * The cached pointer alone cannot answer that, because the caller's
 * destruct can come after PMIx_Finalize, when the cache is empty and the
 * topology already destroyed (or, if it was the host's, still the host's).
 * So finalize records the pointer it released, and that counts too. If
 * hwloc later reuses that address for a topology someone owns, destructing
 * that one leaks it rather than destroying it twice - the safe way round.
 *
 * This runs on the caller's thread, from PMIx_Topology_destruct. It only
 * compares the pointers, and the cache changes only at init and finalize. */
bool pmix_hwloc_topology_is_lent(const void *topology)
{
    if (NULL == topology) {
        return false;
    }
    if (topology == pmix_globals.topology.topology) {
        return true;
    }
    return ((uintptr_t) topology == released_topology);
}

static pmix_status_t setup_topology(pmix_info_t *info, size_t ninfo);

/* Acquire the topology, exactly once per init/finalize cycle.
 *
 * The one-shot latch has to remember the ANSWER, not just the fact that we
 * ran: acquisition can fail without being fatal - a server whose setup fails
 * and was not asked to share its topology carries on running - and a later
 * caller that gets PMIX_SUCCESS back believes there is a topology to read.
 * pmix_hwloc_load_topology() is exactly such a caller: it falls back to
 * setup and, on success, hands the cached topology to PMIx_Load_topology,
 * which would then be a NULL topology reported as success.
 *
 * The latch lives at file scope so pmix_hwloc_finalize can reset it. When
 * it was local to this function it outlived the cache it described, and a
 * second PMIx_Init in the same process got the first cycle's PMIX_SUCCESS
 * back with nothing in the cache. */
pmix_status_t pmix_hwloc_setup_topology(pmix_info_t *info, size_t ninfo)
{
    if (setup_done) {
        return setup_result;
    }
    setup_done = true;
    setup_result = setup_topology(info, ninfo);
    return setup_result;
}

static pmix_status_t setup_topology(pmix_info_t *info, size_t ninfo)
{
    pmix_cb_t cb;
    pmix_proc_t wildcard;
    char *xmlbuffer = NULL;
    int len;
    size_t n;
    pmix_kval_t kv, *kptr;
    pmix_value_t val;
    bool share = false;
    bool found = false;
    bool adopted = false;
    pmix_topology_t *topo;
    char *file;
    pmix_status_t rc;

    pmix_output_verbose(2, pmix_hwloc_output,
                        "%s:%s", __FILE__, __func__);

    /* see if they want us to share the topology with our clients */
    for (n = 0; n < ninfo; n++) {
        if (PMIX_CHECK_KEY(&info[n], PMIX_SERVER_SHARE_TOPOLOGY)) {
            share = PMIX_INFO_TRUE(&info[n]);
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TOPOLOGY2)) {
            if (found) {
                continue;
            }
            /* prefer this option */
            topo = info[n].value.data.topo;
            if (NULL == topo || NULL == topo->topology) {
                /* nothing usable was handed to us */
                continue;
            }
            if (NULL != pmix_globals.topology.source) {
                free(pmix_globals.topology.source);
            }
            /* the host is not required to label the topology it gives us,
             * and strdup(NULL) is undefined - fall back to the unversioned
             * spelling, exactly as the deprecated PMIX_TOPOLOGY path does */
            pmix_globals.topology.source = strdup((NULL == topo->source) ? "hwloc" : topo->source);
            pmix_globals.topology.topology = topo->topology;
            pmix_globals.external_topology = true;
            found = true;
        } else if (PMIX_CHECK_KEY(&info[n], PMIX_TOPOLOGY)) {
            if (!found) { // prefer PMIX_TOPOLOGY2
                if (NULL == info[n].value.data.ptr) {
                    /* nothing usable was handed to us, exactly as the
                     * PMIX_TOPOLOGY2 arm above decides. Taking it anyway
                     * would latch external_topology against a topology we
                     * then discover for ourselves, and pmix_hwloc_finalize
                     * would decline to release it */
                    continue;
                }
                if (NULL != pmix_globals.topology.source) {
                    free(pmix_globals.topology.source);
                }
                pmix_globals.topology.source = strdup("hwloc"); // we cannot know the version they used
                pmix_globals.topology.topology = (hwloc_topology_t) info[n].value.data.ptr;
                pmix_globals.external_topology = true;
            }
        }
    }

    if (NULL != pmix_globals.topology.topology) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s topology externally provided", __FILE__, __func__);
        /* record locally in case someone does a PMIx_Get to retrieve it */
        kv.key = PMIX_TOPOLOGY2;
        kv.value = &val;
        val.type = PMIX_TOPO;
        val.data.topo = &pmix_globals.topology;
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_INTERNAL, &kv);
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s stored", __FILE__, __func__);
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        /* if we need to share it, go do that */
        if (share) {
            goto sharetopo;
        }
        /* otherwise, we are done */
        return PMIX_SUCCESS;
    }
    PMIX_LOAD_PROCID(&wildcard, pmix_globals.myid.nspace, PMIX_RANK_WILDCARD);

    /* try to get it ourselves */
    int fd;
    /* size_t, not uint64_t: one becomes a void* and the other is hwloc's
     * length parameter, so on a build where a pointer is narrower than 64
     * bits the uint64_t spelling truncated silently at the cast */
    size_t addr, size;

    pmix_output_verbose(2, pmix_hwloc_output, "%s:%s checking shmem",
                        __FILE__, __func__);

    /* first try to get the shmem link, if available */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.key = PMIX_HWLOC_SHMEM_FILE;
    cb.proc = &wildcard;
    PMIX_GDS_FETCH_KV(rc, pmix_client_globals.myserver, &cb);
    if (PMIX_SUCCESS != rc) {
        cb.key = NULL;
        PMIX_DESTRUCT(&cb);
        goto tryxml;
    }
    file = popstr(&cb);

    cb.key = PMIX_HWLOC_SHMEM_ADDR;
    PMIX_GDS_FETCH_KV(rc, pmix_client_globals.myserver, &cb);
    if (PMIX_SUCCESS != rc) {
        cb.key = NULL;
        PMIX_DESTRUCT(&cb);
        free(file);
        goto tryxml;
    }
    addr = popsize(&cb);

    cb.key = PMIX_HWLOC_SHMEM_SIZE;
    PMIX_GDS_FETCH_KV(rc, pmix_client_globals.myserver, &cb);
    if (PMIX_SUCCESS != rc) {
        cb.key = NULL;
        PMIX_DESTRUCT(&cb);
        free(file);
        goto tryxml;
    }
    size = popsize(&cb);
    cb.key = NULL;
    PMIX_DESTRUCT(&cb);

    /* Any of the three can come back empty - popstr/popsize report a
     * missing or wrongly-typed value rather than failing the fetch - and
     * the three are only meaningful together. Adopting at SIZE_MAX would
     * hand hwloc a mapping request nothing can satisfy. */
    if (NULL == file || SIZE_MAX == addr || SIZE_MAX == size) {
        if (NULL != file) {
            free(file);
        }
        goto tryxml;
    }

    /* O_NONBLOCK so that a FIFO at the name cannot block the open, and
     * the final component is not followed if it is a symlink */
    if (0 > (fd = open(file, O_RDONLY | O_NONBLOCK | O_NOFOLLOW))) {
        free(file);
        /* it may be that a tool has connected to a remote
         * daemon, in which case the file won't be found.
         * Could also be some other error, but let's not
         * treat this as fatal */
        goto tryself;
    }
    free(file);
    /* adopt only a regular file that belongs to us or to root, that
     * nobody but its owner can write, that has no name other than the one
     * we were given, and that holds at least the region we are told to
     * map.
     *
     * hwloc checks the segment's header and ABI version and then follows
     * every pointer stored in it as it finds them, for as long as the
     * topology is in use. That is correct only while the file can be
     * changed by nobody less privileged than its owner: a group or other
     * write bit lets someone else rewrite it, and a second link means it
     * was not the fresh file the server creates (0600, created exclusively)
     * but one somebody linked in at that name. */
    {
        struct stat sbuf;
        if (0 != fstat(fd, &sbuf) || !S_ISREG(sbuf.st_mode) ||
            (sbuf.st_uid != geteuid() && 0 != sbuf.st_uid) ||
            0 != (sbuf.st_mode & (S_IWGRP | S_IWOTH)) ||
            1 != sbuf.st_nlink ||
            0 > sbuf.st_size || (uint64_t) sbuf.st_size < (uint64_t) size) {
            pmix_output_verbose(2, pmix_hwloc_output,
                                "%s:%s shmem file not adoptable", __FILE__, __func__);
            close(fd);
            goto tryself;
        }
    }
    rc = hwloc_shmem_topology_adopt((hwloc_topology_t *) &pmix_globals.topology.topology, fd, 0,
                                    (void *) addr, size, 0);
    /* the topology has been mmap'd, so the fd is no longer
     * needed regardless of whether the adopt succeeded */
    close(fd);
    if (0 == rc) {
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s shmem adopted",
                            __FILE__, __func__);
        /* got it */
        pmix_asprintf(&pmix_globals.topology.source, "hwloc:%s", HWLOC_VERSION);
        /* record locally in case someone does a PMIx_Get to retrieve it */
        kv.key = PMIX_TOPOLOGY2;
        kv.value = &val;
        val.type = PMIX_TOPO;
        val.data.topo = &pmix_globals.topology;
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_INTERNAL, &kv);
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s stored", __FILE__,
                            __func__);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        /* A directive to share applies however we came by the topology.
         * This path used to return here instead, so a process told to share
         * a topology it had adopted published nothing at all and every one
         * of its clients fell through to discovering the machine for itself
         * - which is the whole cost the sharing exists to avoid. */
        if (share) {
            adopted = true;
            goto sharetopo;
        }
        return PMIX_SUCCESS;
    }

    /* failed to adopt from shmem, so provide some feedback and
     * then fallback to other ways to get the topology */
    if (4 < pmix_output_get_verbosity(pmix_hwloc_output)) {
        print_maps();
    }

tryxml:
    pmix_output_verbose(2, pmix_hwloc_output, "%s:%s checking v2 xml",
                        __FILE__, __func__);

    /* try to get the v2 XML string */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.key = PMIX_HWLOC_XML_V2;
    cb.proc = &wildcard;
    PMIX_GDS_FETCH_KV(rc, pmix_client_globals.myserver, &cb);
    if (PMIX_SUCCESS == rc) {
        file = popstr(&cb);
        if (NULL == file) {
            rc = PMIX_ERR_NOT_FOUND;
        } else {
            rc = load_xml(file);
            free(file);
        }
        cb.key = NULL;
        PMIX_DESTRUCT(&cb);
        if (PMIX_SUCCESS != rc) {
            goto tryv1;
        }

        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s v2 xml adopted", __FILE__, __func__);
        /* record locally in case someone does a PMIx_Get to retrieve it */
        kv.key = PMIX_TOPOLOGY2;
        kv.value = &val;
        val.type = PMIX_TOPO;
        val.data.topo = &pmix_globals.topology;
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_INTERNAL, &kv);
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s stored",
                            __FILE__, __func__);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        if (share) {
            goto sharetopo;
        }
        return rc;
    }

tryv1:

    /* try to get the v1 XML string */
    pmix_output_verbose(2, pmix_hwloc_output,
                        "%s:%s checking v1 xml",
                        __FILE__, __func__);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    cb.key = PMIX_HWLOC_XML_V1;
    cb.proc = &wildcard;
    PMIX_GDS_FETCH_KV(rc, pmix_client_globals.myserver, &cb);
    if (PMIX_SUCCESS == rc) {
        file = popstr(&cb);
        if (NULL == file) {
            rc = PMIX_ERR_NOT_FOUND;
        } else {
            rc = load_xml(file);
            free(file);
        }
        cb.key = NULL;
        PMIX_DESTRUCT(&cb);
        if (PMIX_SUCCESS != rc) {
            goto tryself;
        }
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s v1 xml adopted", __FILE__, __func__);

        /* record locally in case someone does a PMIx_Get to retrieve it */
        kv.key = PMIX_TOPOLOGY2;
        kv.value = &val;
        val.type = PMIX_TOPO;
        val.data.topo = &pmix_globals.topology;
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_INTERNAL, &kv);
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s stored",
                            __FILE__, __func__);
        if (PMIX_SUCCESS != rc) {
            PMIX_ERROR_LOG(rc);
        }
        if (share) {
            goto sharetopo;
        }
        return rc;
    }

tryself:
    /* did they give us one to use? */
    if (NULL != topo_file) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s using MCA provided topo file", __FILE__, __func__);

        if (0 != hwloc_topology_init((hwloc_topology_t *) &pmix_globals.topology.topology)) {
            return PMIX_ERR_TAKE_NEXT_OPTION;
        }
        if (0 != hwloc_topology_set_xml((hwloc_topology_t) pmix_globals.topology.topology, topo_file)) {
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto discard;
        }
        /* since we are loading this from an external source, we have to
         * explicitly set a flag so hwloc sets things up correctly
         */
        if (0 != set_flags(pmix_globals.topology.topology, HWLOC_TOPOLOGY_FLAG_IS_THISSYSTEM)) {
            rc = PMIX_ERROR;
            goto discard;
        }
        /* now load the topology */
        if (0 != hwloc_topology_load(pmix_globals.topology.topology)) {
            rc = PMIX_ERROR;
            goto discard;
        }
        /* we don't know the version */
        if (NULL != pmix_globals.topology.source) {
            free(pmix_globals.topology.source);
        }
        pmix_globals.topology.source = strdup("hwloc");
    } else {
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s doing discovery",
                            __FILE__, __func__);
        /* we weren't given a topology, so get it for ourselves */
        if (0 != hwloc_topology_init((hwloc_topology_t *) &pmix_globals.topology.topology)) {
            return PMIX_ERR_TAKE_NEXT_OPTION;
        }

        if (0 != set_flags(pmix_globals.topology.topology, 0)) {
            rc = PMIX_ERR_INIT;
            goto discard;
        }

        if (0 != hwloc_topology_load(pmix_globals.topology.topology)) {
            PMIX_ERROR_LOG(PMIX_ERR_NOT_SUPPORTED);
            rc = PMIX_ERR_NOT_SUPPORTED;
            goto discard;
        }
        /* this is the one place we sensed the machine ourselves, so the
         * driver's GPU identities belong to it - and the export below
         * carries them to our clients */
        (void) pmix_hwloc_add_driver_identities(pmix_globals.topology.topology, NULL);
        pmix_asprintf(&pmix_globals.topology.source, "hwloc:%s", HWLOC_VERSION);
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s discovery complete - source %s", __FILE__, __func__,
                            pmix_globals.topology.source);
    }

    /* record locally in case someone does a PMIx_Get to retrieve it */
    kv.key = PMIX_TOPOLOGY2;
    kv.value = &val;
    val.type = PMIX_TOPO;
    val.data.topo = &pmix_globals.topology;
    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &pmix_globals.myid, PMIX_INTERNAL, &kv);
    pmix_output_verbose(2, pmix_hwloc_output, "%s:%s stored", __FILE__,
                        __func__);

    /* if we don't need to share it, then we are done */
    if (!share) {
        return PMIX_SUCCESS;
    }

sharetopo:
    /* setup the XML representation(s) */
    pmix_output_verbose(2, pmix_hwloc_output,
                        "%s:%s sharing topology",
                        __FILE__, __func__);

    /* pass the topology as a v2 xml string */
    if (0 == hwloc_topology_export_xmlbuffer(pmix_globals.topology.topology, &xmlbuffer, &len, 0)) {
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s export v2 xml",
                            __FILE__, __func__);
        kptr = PMIX_NEW(pmix_kval_t);
        kptr->key = strdup(PMIX_HWLOC_XML_V2);
        kptr->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
        PMIX_VALUE_LOAD(kptr->value, xmlbuffer, PMIX_STRING);
        pmix_list_append(&pmix_server_globals.gdata, &kptr->super);
        /* save it with the deprecated key for older RMs */
        kptr = PMIX_NEW(pmix_kval_t);
        kptr->key = strdup(PMIX_LOCAL_TOPO);
        kptr->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
        PMIX_VALUE_LOAD(kptr->value, xmlbuffer, PMIX_STRING);
        pmix_list_append(&pmix_server_globals.gdata, &kptr->super);
        hwloc_free_xmlbuffer(pmix_globals.topology.topology, xmlbuffer);
    }
    /* and as a v1 xml string, should an older client attach */
    if (0 == hwloc_topology_export_xmlbuffer(pmix_globals.topology.topology, &xmlbuffer, &len,
                                             HWLOC_TOPOLOGY_EXPORT_XML_FLAG_V1)) {
        pmix_output_verbose(2, pmix_hwloc_output, "%s:%s export v1 xml",
                            __FILE__, __func__);
        kptr = PMIX_NEW(pmix_kval_t);
        kptr->key = strdup(PMIX_HWLOC_XML_V1);
        kptr->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
        PMIX_VALUE_LOAD(kptr->value, xmlbuffer, PMIX_STRING);
        hwloc_free_xmlbuffer(pmix_globals.topology.topology, xmlbuffer);
        pmix_list_append(&pmix_server_globals.gdata, &kptr->super);
        /* cannot support the deprecated PMIX_LOCAL_TOPO key here as it would
         * overwrite the HWLOC v2 string */
    }

    /* if they specified no shared memory, then we are done */
    if (VMEM_HOLE_NONE == hole_kind) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s no shmem requested", __FILE__, __func__);
        return PMIX_SUCCESS;
    }
    /* An adopted topology lives in someone else's mapping, and
     * hwloc_shmem_topology_write() cannot re-export one: it reports a
     * length like any other topology and then takes SIGBUS on the write.
     * The XML above is what we can share, and it is enough - a client that
     * finds no shmem keys reads the XML rather than discovering the machine
     * itself. */
    if (adopted) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s adopted topology - sharing xml only",
                            __FILE__, __func__);
        return PMIX_SUCCESS;
    }

    /* get the size of the topology shared memory segment */
    if (0 != hwloc_shmem_topology_get_length(pmix_globals.topology.topology, &shmemsize, 0)) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s hwloc topology shmem not available",
                            PMIX_NAME_PRINT(&pmix_globals.myid));
        return PMIX_SUCCESS;
    }

    /* try and find a hole */
    if (PMIX_SUCCESS != pmix_vmem_find_hole(hole_kind, &shmemaddr, shmemsize)) {
        /* we couldn't find a hole, so don't use the shmem support */
        if (4 < pmix_output_get_verbosity(pmix_hwloc_output)) {
            print_maps();
        }
        return PMIX_SUCCESS;
    }
    /* there must be room for it in the server's session tmpdir, where it
     * is created so that it goes with the directory */
    if (PMIX_SUCCESS != enough_space(pmix_server_globals.tmpdir, shmemsize, &amount_space_avail,
                                     &space_available)) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s an error occurred while determining "
                            "whether or not a topology file could be created in %s.",
                            PMIX_NAME_PRINT(&pmix_globals.myid), pmix_server_globals.tmpdir);
        return PMIX_SUCCESS;
    }
    if (!space_available) {
        if (1 < pmix_output_get_verbosity(pmix_hwloc_output)) {
            pmix_show_help("help-ploc.txt", "target full", true, pmix_server_globals.tmpdir,
                           pmix_globals.hostname, (unsigned long) shmemsize,
                           (unsigned long long) amount_space_avail);
        }
        return PMIX_SUCCESS;
    }
    /* Create it relative to a descriptor on the directory, and keep that
     * to check and remove it by: the directory is the server's session
     * tmpdir, which a host may have given to the job's user, and a name
     * resolved again later need not lead back to it. Whatever it leaves
     * set on a failure, shmem_file_discard() undoes */
    rc = create_shmem_file();
    if (PMIX_SUCCESS != rc) {
        shmem_file_discard();
        return PMIX_SUCCESS;
    }
    /* populate the shmem segment with the topology */
    if (0 != hwloc_shmem_topology_write(pmix_globals.topology.topology, shmemfd, 0,
                                        (void *) shmemaddr, shmemsize, 0)) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s an error (%s) occurred while writing topology to %s",
                            PMIX_NAME_PRINT(&pmix_globals.myid), strerror(errno), shmemfile);
        shmem_file_discard();
        return PMIX_SUCCESS;
    }
    /* and the name must still lead to the file written - a client opens
     * it by name */
    if (!shmem_file_is_ours()) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s %s is no longer the topology file this server wrote",
                            PMIX_NAME_PRINT(&pmix_globals.myid), shmemfile);
        shmem_file_discard();
        return PMIX_SUCCESS;
    }
    pmix_output_verbose(2, pmix_hwloc_output, "%s:%s exported shmem",
                        __FILE__, __func__);

    /* add the requisite key-values to the global data to be
     * given to each client for older PMIx versions */
    kptr = PMIX_NEW(pmix_kval_t);
    kptr->key = strdup(PMIX_HWLOC_SHMEM_FILE);
    kptr->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
    PMIX_VALUE_LOAD(kptr->value, shmemfile, PMIX_STRING);
    pmix_list_append(&pmix_server_globals.gdata, &kptr->super);

    kptr = PMIX_NEW(pmix_kval_t);
    kptr->key = strdup(PMIX_HWLOC_SHMEM_ADDR);
    kptr->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
    PMIX_VALUE_LOAD(kptr->value, &shmemaddr, PMIX_SIZE);
    pmix_list_append(&pmix_server_globals.gdata, &kptr->super);

    kptr = PMIX_NEW(pmix_kval_t);
    kptr->key = strdup(PMIX_HWLOC_SHMEM_SIZE);
    kptr->value = (pmix_value_t *) malloc(sizeof(pmix_value_t));
    PMIX_VALUE_LOAD(kptr->value, &shmemsize, PMIX_SIZE);
    pmix_list_append(&pmix_server_globals.gdata, &kptr->super);

    return PMIX_SUCCESS;

discard:
    /* Acquisition failed after hwloc handed us a topology object. Destroying
     * it is only half the job: the cached pointer has to be cleared with it,
     * because everything downstream reads pmix_globals.topology.topology and
     * nothing re-checks whether setup succeeded. A server that was not asked
     * to share its topology treats this failure as non-fatal and carries
     * straight on to open the pnet and pgpu components, which walk that
     * pointer; and pmix_hwloc_finalize() destroys whatever it finds there,
     * which on a freed topology is a second destroy of the same object. */
    hwloc_topology_destroy(pmix_globals.topology.topology);
    pmix_globals.topology.topology = NULL;
    return rc;
}

pmix_status_t pmix_hwloc_load_topology(pmix_topology_t *topo)
{
    pmix_cb_t cb;
    pmix_proc_t wildcard;
    pmix_status_t rc;
    pmix_topology_t *t;
    bool source_given;

    /* reachable from the public PMIx_Load_topology with whatever the caller
     * passed, and this is both the IN parameter (they may stipulate a source)
     * and the OUT parameter (we fill in the topology) - so there is nothing
     * to do with a NULL. Screen it here as the siblings below do, rather
     * than dereferencing it blind. */
    if (NULL == topo) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* the one source that is not hwloc's is the library's own flat form,
     * which would label the topology handed back as XML */
    if (!pmix_hwloc_source_ok(topo->source)) {
        return PMIX_ERR_BAD_PARAM;
    }
    source_given = (NULL != topo->source);

    pmix_output_verbose(2, pmix_hwloc_output, "%s:%s", __FILE__, __func__);

    /* A source the caller names is a request for hwloc's topology - there
     * is no other - and the version it may carry ("hwloc:2.12.2") is not
     * one this library could serve otherwise, so it is not compared. If we
     * already have the topology, that is the answer. */
    if (NULL != pmix_globals.topology.topology) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s returning current version", __FILE__, __func__);
        if (!source_given) {
            /* read-only static source - caller must not free it */
            topo->source = (char *) pmix_hwloc_load_source;
        }
        topo->topology = pmix_globals.topology.topology;
        return PMIX_SUCCESS;
    }

    /* see if we have it in storage */
    pmix_output_verbose(2, pmix_hwloc_output, "%s:%s checking storage",
                        __FILE__, __func__);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&wildcard, pmix_globals.myid.nspace, PMIX_RANK_WILDCARD);
    cb.proc = &wildcard;
    cb.copy = true;
    cb.key = PMIX_TOPOLOGY2;
    PMIX_GDS_FETCH_KV(rc, pmix_client_globals.myserver, &cb);
    if (PMIX_SUCCESS == rc) {
        cb.key = NULL;
        t = popptr(&cb);
        PMIX_DESTRUCT(&cb);
        if (NULL != t) {
            pmix_output_verbose(2, pmix_hwloc_output,
                                "%s:%s found in storage", __FILE__, __func__);
            /* populate the caller's topology (unless it IS our cache). A
             * caller-provided source stays theirs; otherwise report the
             * read-only static source they must not free. */
            if (topo != &pmix_globals.topology) {
                if (!source_given) {
                    topo->source = (char *) pmix_hwloc_load_source;
                }
                topo->topology = t->topology;
            }
            /* popptr handed us ownership of the fetched container. Adopt
             * its topology and source directly into our cache, then free
             * the now-empty struct - otherwise the container and its
             * source string leak on every call down this path. */
            pmix_globals.topology.source = t->source;
            pmix_globals.topology.topology = t->topology;
            free(t);
            return PMIX_SUCCESS;
        }
    }

    /* we don't have it - better set it up */
    pmix_output_verbose(2, pmix_hwloc_output,
                        "%s:%s nothing found - calling setup", __FILE__, __func__);
    rc = pmix_hwloc_setup_topology(NULL, 0);
    if (PMIX_SUCCESS == rc && topo != &pmix_globals.topology) {
        /* setup populated our cache; hand the caller the shared topology
         * plus a read-only static source (unless they provided their own) */
        if (!source_given) {
            topo->source = (char *) pmix_hwloc_load_source;
        }
        topo->topology = pmix_globals.topology.topology;
    }
    return rc;
}

pmix_status_t pmix_hwloc_generate_cpuset_string(const pmix_cpuset_t *cpuset,
                                                char **cpuset_string)
{
    char *tmp;

    if (NULL == cpuset) {
        *cpuset_string = NULL;
        return PMIX_ERR_BAD_PARAM;
    }

    /* whatever the source says, the bitmap is hwloc's - unless it is the
     * flat form, which is a string */
    if (!pmix_hwloc_source_ok(cpuset->source)) {
        *cpuset_string = NULL;
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    /* a process that is not bound has no set to render - as
     * generate_locality_string answers for one */
    if (NULL == cpuset->bitmap) {
        *cpuset_string = NULL;
        return PMIX_SUCCESS;
    }

    /* the return is the character count, with -1 signalling error - see the
     * note in pmix_hwloc_pack_cpuset. On error tmp is not set, so it must not
     * be handed to pmix_asprintf. */
    if (0 > hwloc_bitmap_list_asprintf(&tmp, cpuset->bitmap)) {
        *cpuset_string = NULL;
        return PMIX_ERROR;
    }
    if (0 > pmix_asprintf(cpuset_string, "hwloc:%s", tmp)) {
        /* never a NULL string with success: that says "not bound" */
        free(tmp);
        *cpuset_string = NULL;
        return PMIX_ERR_NOMEM;
    }
    free(tmp);

    return PMIX_SUCCESS;
}

/* Walk the numbers of a list, giving back the largest. Refused are an
 * index past max_cpu_index, and a list that names more processors in all
 * than there are indices up to it. hwloc names each processor once, so
 * only a list that repeats itself can do that - and hwloc sets a range's
 * bits again each time it is repeated. */
static bool scan_cpulist(const char *list, unsigned long *largest)
{
    const char *p = list;
    char *next;
    unsigned long val, first = 0;
    unsigned long left; // how many more the list may name
    bool range = false;

    *largest = 0;
    if (NULL == list) {
        return false;
    }
    left = (ULONG_MAX == max_cpu_index) ? ULONG_MAX : max_cpu_index + 1;
    /* walk the numbers the way hwloc_bitmap_list_sscanf does: skip empty
     * ranges, read a number in any base strtoul accepts, then step over
     * the one character that follows it. A "N-" range is open-ended, can
     * only end the list and costs nothing, so its N counts as one */
    while ('\0' != *p) {
        while (',' == *p || ' ' == *p) {
            ++p;
        }
        if ('\0' == *p) {
            break;
        }
        errno = 0;
        val = strtoul(p, &next, 0);
        if (next == p) {
            /* hwloc refuses this too */
            return false;
        }
        if (ERANGE == errno || val > max_cpu_index) {
            return false;
        }
        if (val > *largest) {
            *largest = val;
        }
        if (!range && '-' == *next && '\0' != next[1]) {
            /* the range is counted at its end */
            range = true;
            first = val;
        } else {
            if (!range) {
                first = val;
            }
            range = false;
            /* hwloc takes a range that runs backwards for an empty one */
            if (val >= first) {
                if (val - first >= left) {
                    return false;
                }
                left -= val - first + 1;
            }
        }
        if ('\0' == *next) {
            break;
        }
        p = next + 1;
    }
    return true;
}

bool pmix_hwloc_cpulist_ok(const char *list)
{
    unsigned long largest;

    return scan_cpulist(list, &largest);
}

size_t pmix_hwloc_cpulist_size(const char *list)
{
    unsigned long largest;
    size_t need, words;

    if (!scan_cpulist(list, &largest)) {
        return 0;
    }
    /* hwloc allocates whole words, 512 bits to begin with, and doubles */
    need = largest / (8 * sizeof(unsigned long)) + 1;
    words = 512 / (8 * sizeof(unsigned long));
    while (words < need) {
        words *= 2;
    }
    return words * sizeof(unsigned long);
}

static bool xml_space(char c)
{
    return (' ' == c || '\t' == c || '\n' == c || '\r' == c);
}

/* The two lines that can come before the first element: "<?xml ... ?>" and
 * "<!DOCTYPE topology SYSTEM ... >". A DOCTYPE in any form but the one
 * hwloc writes is not taken for a header. p is at the '<'. Returns the
 * character after the '>', or NULL. A '[' begins the declarations of
 * entities, and an encoding other than UTF-8 would have libxml2 read other
 * characters than we do. Quotes come in pairs, so the '>' found is not
 * inside one. */
static const char *xml_header(const char *p)
{
    static const char enc[] = "encoding";
    static const char utf8[] = "=\"UTF-8\"";
    const char *end;
    bool quoted = false;

    end = strchr(p, '>');
    if (NULL == end) {
        return NULL;
    }
    for (++p; p < end; p++) {
        if ('<' == *p || '[' == *p || '\'' == *p) {
            return NULL;
        }
        if ('"' == *p) {
            quoted = !quoted;
        } else if (0 == strncmp(p, enc, strlen(enc)) &&
                   0 != strncasecmp(p + strlen(enc), utf8, strlen(utf8))) {
            return NULL;
        }
    }
    return quoted ? NULL : end + 1;
}

/* Whether [p, end) is digits alone, and a number no larger than max */
static bool xml_number_ok(const char *p, const char *end, unsigned long max)
{
    unsigned long val = 0, digit;

    if (p == end) {
        return false;
    }
    for (; p < end; p++) {
        if ('0' > *p || '9' < *p) {
            return false;
        }
        digit = *p - '0';
        if (val > max / 10 || digit > max - 10 * val) {
            return false;
        }
        val = 10 * val + digit;
    }
    return true;
}

/* Whether the attribute or element whose name ends at "end" is "attr". A
 * name can follow a namespace, which libxml2 leaves out of it. */
static bool xml_name_is(const char *start, const char *end, const char *attr)
{
    size_t len = strlen(attr);
    const char *name;

    if ((size_t) (end - start) < len || 0 != strncmp(end - len, attr, len)) {
        return false;
    }
    name = end - len;
    /* not the end of a longer one: "subtype" is not "type" */
    return (name == start ||
            !(isalnum((unsigned char) name[-1]) || NULL != strchr("_-.", name[-1])));
}

/* Whether hwloc may take a type attribute for a PU or a NUMA node. It goes
 * by the first two letters, in either case ("NUMANode", "node"), and
 * libxml2 reads letters written as character references. */
static bool xml_type_is_indexed(const char *p, const char *end)
{
    return (NULL != memchr(p, '&', end - p) || 0 == strncasecmp(p, "pu", 2) ||
            0 == strncasecmp(p, "nu", 2) || 0 == strncasecmp(p, "no", 2));
}

/* Whether a type attribute is that of an I/O or Misc object, as hwloc writes
 * it. Those have no sets of CPUs and nodes; every other object does. */
static bool xml_type_has_no_sets(const char *p, const char *end)
{
    static const char *const types[] = {"Misc", "Bridge", "PCIDev", "OSDev"};
    size_t n, len = end - p;

    for (n = 0; n < sizeof(types) / sizeof(types[0]); n++) {
        if (len == strlen(types[n]) && 0 == strncmp(p, types[n], len)) {
            return true;
        }
    }
    return false;
}

/* The name of an attribute as hwloc's own reader takes it: lower-case
 * letters and underscores, with the '=' and the quote right behind. p is
 * where the previous attribute ended. Returns NULL for any other form, at
 * which that reader stops and leaves out the rest of the element's
 * attributes. */
static const char *xml_plain_name(const char *p, const char *quote)
{
    size_t len;

    while (xml_space(*p)) {
        ++p;
    }
    len = strspn(p, "abcdefghijklmnopqrstuvwxyz_");
    return ('=' == p[len] && quote == p + len + 1) ? p : NULL;
}

/* Whether hwloc's own reader knows every character reference in a value. It
 * stops at one it does not know, as above. */
static bool xml_plain_value(const char *p, const char *end)
{
    static const char *const refs[] = {"&#10;", "&#13;", "&#9;", "&quot;", "&lt;", "&gt;", "&amp;"};
    size_t n;

    while (NULL != (p = memchr(p, '&', end - p))) {
        for (n = 0; n < sizeof(refs) / sizeof(refs[0]); n++) {
            if (0 == strncmp(p, refs[n], strlen(refs[n]))) {
                break;
            }
        }
        if (sizeof(refs) / sizeof(refs[0]) == n) {
            return false;
        }
        ++p;
    }
    return true;
}

/* The attributes an object can be required to have */
#define PMIX_XML_OS_INDEX         0x01
#define PMIX_XML_CPUSET           0x02
#define PMIX_XML_COMPLETE_CPUSET  0x04
#define PMIX_XML_NODESET          0x08
#define PMIX_XML_COMPLETE_NODESET 0x10

static unsigned int xml_required_attr(const char *name, size_t len)
{
    static const struct {
        const char *name;
        unsigned int flag;
    } attrs[] = {{"os_index", PMIX_XML_OS_INDEX},
                 {"cpuset", PMIX_XML_CPUSET},
                 {"complete_cpuset", PMIX_XML_COMPLETE_CPUSET},
                 {"nodeset", PMIX_XML_NODESET},
                 {"complete_nodeset", PMIX_XML_COMPLETE_NODESET}};
    size_t n;

    for (n = 0; n < sizeof(attrs) / sizeof(attrs[0]); n++) {
        if (len == strlen(attrs[n].name) && 0 == strncmp(name, attrs[n].name, len)) {
            return attrs[n].flag;
        }
    }
    return 0;
}

/* Whether an object has the attributes hwloc gives it on export. The index
 * of a PU or a NUMA node sizes the topology's sets. Every object but an I/O
 * or Misc one has a cpuset, and a NUMA node or a memory-side cache a
 * nodeset. A set comes with its complete one, and a nodeset with a cpuset. */
static bool xml_object_ok(unsigned int has, bool indexed, bool memory, bool no_sets)
{
    if (indexed && !(has & PMIX_XML_OS_INDEX)) {
        return false;
    }
    if (!(has & PMIX_XML_CPUSET) != !(has & PMIX_XML_COMPLETE_CPUSET) ||
        !(has & PMIX_XML_NODESET) != !(has & PMIX_XML_COMPLETE_NODESET)) {
        return false;
    }
    if (!(has & PMIX_XML_CPUSET)) {
        return (no_sets && !(has & PMIX_XML_NODESET));
    }
    return (!memory || (has & PMIX_XML_NODESET));
}

/* An element, from the character after its '<' to its '>'. Only a double
 * quote can begin a value, as hwloc's own reader has it. The object count
 * of a distances section is a plain number in range, and so is the index
 * of a PU or a NUMA node: the topology's sets are as large as those
 * indices. An object also has the attributes hwloc gives it, where both
 * of hwloc's readers see them; the one that uses libxml2 passes over an
 * empty value. */
static bool xml_attributes_ok(const char *start, const char *end)
{
    const char *p, *name, *value, *prev, *plain;
    bool indexed = false, memory = false, index_ok = true, typed = false, no_sets = true;
    bool readable = true;
    unsigned int has = 0;

    /* past the element's name; one that begins with a quote or '=' has none */
    for (prev = start; prev < end && !xml_space(*prev) && '"' != *prev && '=' != *prev; prev++) {
        continue;
    }
    p = start;
    while (p < end) {
        if ('"' != *p) {
            if ('\'' == *p) {
                return false;
            }
            ++p;
            continue;
        }
        plain = xml_plain_name(prev, p);
        /* back from the quote to the end of the name */
        name = p;
        while (name > start && xml_space(name[-1])) {
            --name;
        }
        if (name == start || '=' != name[-1]) {
            return false;
        }
        --name;
        while (name > start && xml_space(name[-1])) {
            --name;
        }
        value = ++p;
        p = memchr(p, '"', end - p);
        if (NULL == p) {
            return false;
        }
        if (xml_name_is(start, name, "nbobjs")) {
            if (!xml_number_ok(value, p, PMIX_HWLOC_XML_MAX_OBJS)) {
                return false;
            }
        } else if (xml_name_is(start, name, "os_index")) {
            index_ok = index_ok && xml_number_ok(value, p, max_cpu_index);
        } else if (xml_name_is(start, name, "type")) {
            typed = true;
            no_sets = no_sets && xml_type_has_no_sets(value, p);
            if (xml_type_is_indexed(value, p)) {
                indexed = true;
                memory = memory || 0 != strncasecmp(value, "pu", 2);
            } else if (0 == strncasecmp(value, "me", 2)) {
                memory = true;
            }
        }
        readable = readable && NULL != plain && xml_plain_value(value, p);
        if (readable && p > value) {
            has |= xml_required_attr(plain, name - plain);
        }
        prev = ++p;
    }
    if (indexed && !index_ok) {
        return false;
    }
    /* other elements name a type too, a distances section one */
    for (name = start; name < end && !xml_space(*name); name++) {
        continue;
    }
    if (!xml_name_is(start, name, "object")) {
        return true;
    }
    return xml_object_ok(has, indexed, memory, typed && no_sets);
}

bool pmix_hwloc_xml_ok(const char *xml, size_t len)
{
    static const char doctype[] = "<!DOCTYPE topology SYSTEM \"";
    const char *p, *end;
    unsigned int depth = 0;
    bool started = false;

    /* hwloc takes the length as an int */
    if (NULL == xml || 0 == len || INT_MAX < len || strnlen(xml, len) != len - 1) {
        return false;
    }
    /* a first character other than '<' could begin another encoding */
    if ('<' != *xml) {
        return false;
    }
    for (p = strchr(xml, '<'); NULL != p; p = strchr(p, '<')) {
        if (!started && (0 == strncmp(p, "<?xml ", 6) || 0 == strncmp(p, doctype, strlen(doctype)))) {
            p = xml_header(p);
            if (NULL == p) {
                return false;
            }
            continue;
        }
        /* no comment, CDATA section or processing instruction: hwloc
         * writes none, and its own reader does not know them */
        if ('!' == p[1] || '?' == p[1]) {
            return false;
        }
        started = true;
        /* the exporters escape both characters within a value, so the
         * element ends at the first '>', with no '<' before it */
        end = strchr(p, '>');
        if (NULL == end || NULL != memchr(p + 1, '<', end - p - 1)) {
            return false;
        }
        if ('/' == p[1]) {
            if (0 == depth) {
                return false;
            }
            --depth;
        } else {
            if (PMIX_HWLOC_XML_MAX_DEPTH == depth || !xml_attributes_ok(p + 1, end)) {
                return false;
            }
            if ('/' != end[-1]) {
                ++depth;
            }
        }
        p = end + 1;
    }
    return started;
}

pmix_status_t pmix_hwloc_parse_cpuset_string(const char *cpuset_string, pmix_cpuset_t *cpuset)
{
    const char *src;
    bool set_source = false;
    pmix_status_t rc;
    int hrc;

    /* both of these come straight from the caller of the public
     * PMIx_Parse_cpuset_string, which does not screen them - a NULL string
     * used to be handed to strchr and crash the library */
    if (NULL == cpuset_string || NULL == cpuset) {
        return PMIX_ERR_BAD_PARAM;
    }
    /* the one source that is not hwloc's is the library's own flat form,
     * which would label the bitmap built here as a string */
    if (!pmix_hwloc_source_ok(cpuset->source)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* The string is formatted as "<source>:<bitmap>". Whatever the source
     * says, the bitmap is hwloc's - there is no other - and the source may
     * carry a version ("hwloc:2.12.2:0-3"). A list never holds a colon, so
     * it is what follows the last one. */
    src = strrchr(cpuset_string, ':');
    if (NULL == src) {
        /* bad string */
        return PMIX_ERR_BAD_PARAM;
    }
    ++src;  /* advance past the ':' delimiter */
    if (!pmix_hwloc_cpulist_ok(src)) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* a source the caller set is theirs, and stays as it is */
    if (NULL == cpuset->source) {
        cpuset->source = strdup("hwloc");
        if (NULL == cpuset->source) {
            return PMIX_ERR_NOMEM;
        }
        set_source = true;
    }
    /* leave nothing half-built behind: a caller that gets an error back
     * has no reason to destruct the cpuset, so anything we allocated here
     * would simply leak */
    cpuset->bitmap = hwloc_bitmap_alloc();
    if (NULL == cpuset->bitmap) {
        rc = PMIX_ERR_NOMEM;
        goto unwind;
    }
    hrc = hwloc_bitmap_list_sscanf(cpuset->bitmap, src);
    if (0 != hrc) {
        hwloc_bitmap_free(cpuset->bitmap);
        cpuset->bitmap = NULL;
        rc = PMIX_ERR_BAD_PARAM;
        goto unwind;
    }
    return PMIX_SUCCESS;

unwind:
    if (set_source) {
        free(cpuset->source);
        cpuset->source = NULL;
    }
    return rc;
}

pmix_status_t pmix_hwloc_generate_locality_string(const pmix_cpuset_t *cpuset, char **loc)
{
    char *locality = NULL, *tmp, *t2;
    unsigned depth, d;
    hwloc_cpuset_t result;
    hwloc_obj_type_t type;

    if (NULL == cpuset) {
        *loc = NULL;
        return PMIX_ERR_BAD_PARAM;
    }

    /* whatever the source says, the bitmap is hwloc's - unless it is the
     * flat form, which is a string */
    if (!pmix_hwloc_source_ok(cpuset->source)) {
        *loc = NULL;
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    /* if this proc is not bound, then there is no locality. We
     * know it isn't bound if the bitmap is NULL, or if it is
     * all 1's */
    if (NULL == cpuset->bitmap || hwloc_bitmap_isfull(cpuset->bitmap)) {
        *loc = NULL;
        return PMIX_SUCCESS;
    }

    /* every question below is asked of the cached topology, and hwloc
     * dereferences what it is handed - see the note in pmix_hwloc_get_cpuset
     * on why the cache can be empty here */
    if (NULL == pmix_globals.topology.topology) {
        *loc = NULL;
        return PMIX_ERR_NOT_AVAILABLE;
    }

    /* we are going to use a bitmap to save the results so
     * that we can use a hwloc utility to print them */
    result = hwloc_bitmap_alloc();

    /* get the max depth of the topology */
    depth = hwloc_topology_get_depth(pmix_globals.topology.topology);

    /* start at the first depth below the top machine level */
    for (d = 1; d < depth; d++) {
        /* get the object type at this depth */
        type = hwloc_get_depth_type(pmix_globals.topology.topology, d);
        /* if it isn't one of interest, then ignore it */
        if (HWLOC_OBJ_NUMANODE != type && HWLOC_OBJ_PACKAGE != type &&
            HWLOC_OBJ_L1CACHE != type && HWLOC_OBJ_L2CACHE != type && HWLOC_OBJ_L3CACHE != type &&
            HWLOC_OBJ_CORE != type && HWLOC_OBJ_PU != type) {
            continue;
        }

        if (0 > get_locality_string_by_depth(d, cpuset->bitmap, result)) {
            continue;
        }

        /* it should be impossible, but allow for the possibility
         * that we came up empty at this depth */
        if (!hwloc_bitmap_iszero(result)) {
            /* the return is the character count, with -1 signalling error -
             * see the note in pmix_hwloc_pack_cpuset. On error tmp is not
             * set, so it must not be printed or freed. Dropping the level
             * instead would hand back a locality string that is silently
             * missing a token, which reads as "these two do not share it" */
            if (0 > hwloc_bitmap_list_asprintf(&tmp, result)) {
                goto nomem;
            }
            switch (type) {
                case HWLOC_OBJ_NUMANODE:
                    pmix_asprintf(&t2, "%sNM%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                case HWLOC_OBJ_PACKAGE:
                    pmix_asprintf(&t2, "%sSK%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                case HWLOC_OBJ_L3CACHE:
                    pmix_asprintf(&t2, "%sL3%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                case HWLOC_OBJ_L2CACHE:
                    pmix_asprintf(&t2, "%sL2%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                case HWLOC_OBJ_L1CACHE:
                    pmix_asprintf(&t2, "%sL1%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                case HWLOC_OBJ_CORE:
                    pmix_asprintf(&t2, "%sCR%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                case HWLOC_OBJ_PU:
                    pmix_asprintf(&t2, "%sHT%s:", (NULL == locality) ? "" : locality, tmp);
                    if (NULL != locality) {
                        free(locality);
                    }
                    locality = t2;
                    break;
                default:
                    /* just ignore it */
                    break;
            }
            free(tmp);
        }
        hwloc_bitmap_zero(result);
    }

    if (0 == get_locality_string_by_depth(HWLOC_TYPE_DEPTH_NUMANODE, cpuset->bitmap, result)) {
        /* it should be impossible, but allow for the possibility
         * that we came up empty at this depth */
        if (!hwloc_bitmap_iszero(result)) {
            if (0 > hwloc_bitmap_list_asprintf(&tmp, result)) {
                goto nomem;
            }
            pmix_asprintf(&t2, "%sNM%s:", (NULL == locality) ? "" : locality, tmp);
            if (NULL != locality) {
                free(locality);
            }
            locality = t2;
            free(tmp);
        }
        hwloc_bitmap_zero(result);
    }

    hwloc_bitmap_free(result);

    /* remove the trailing colon */
    if (NULL != locality) {
        locality[strlen(locality) - 1] = '\0';
    }
    *loc = locality;
    return PMIX_SUCCESS;

nomem:
    hwloc_bitmap_free(result);
    if (NULL != locality) {
        free(locality);
    }
    *loc = NULL;
    return PMIX_ERR_NOMEM;
}

/* The locality codes pmix_hwloc_generate_locality_string emits, in the same
 * order they are tested for below. */
static const char *pmix_hwloc_locality_types[] = {"NM", "SK", "L3", "L2",
                                                  "L1", "CR", "HT", NULL};

/* Find the first locality token in a locality string, or NULL if the string
 * was not produced by us.
 *
 * pmix_hwloc_generate_locality_string emits a bare colon-separated list of
 * two-letter type codes with their bitmaps -- "SK0:L20:CR0:HT0" -- with no
 * provider prefix, and that is exactly what a host environment stores as
 * PMIX_LOCALITY_STRING. Some callers nonetheless hand us an "hwloc:"-prefixed
 * string, which is what this routine used to demand. Accept both: requiring
 * the prefix made the usage documented for PMIx_Get_relative_locality -- pass
 * it the strings returned by PMIx_server_generate_locality_string -- fail with
 * PMIX_ERR_TAKE_NEXT_OPTION and report no locality at all.
 *
 * An unprefixed string is only claimed when it actually starts with one of our
 * type codes, so a string belonging to some other provider is still passed
 * along rather than misparsed.
 */
static const char *pmix_hwloc_locality_payload(const char *locality)
{
    size_t n;

    if (NULL == locality) {
        return NULL;
    }
    if (0 == strncasecmp(locality, "hwloc:", strlen("hwloc:"))) {
        return &locality[strlen("hwloc:")];
    }
    for (n = 0; NULL != pmix_hwloc_locality_types[n]; n++) {
        if (0 == strncasecmp(locality, pmix_hwloc_locality_types[n], 2)) {
            return locality;
        }
    }
    return NULL;
}

pmix_status_t pmix_hwloc_get_relative_locality(const char *locality1,
                                               const char *locality2,
                                               pmix_locality_t *loc)
{
    pmix_locality_t locality;
    const char *loc1, *loc2;
    char **set1, **set2;
    hwloc_bitmap_t bit1, bit2;
    size_t n1, n2;
    pmix_status_t rc = PMIX_ERR_TAKE_NEXT_OPTION;

    /* the answer is written through "loc" on every path that gets past the
     * checks below, so a NULL for it is a store to address zero - see the
     * companion checks in parse_cpuset_string/get_cpuset */
    if (NULL == loc) {
        return PMIX_ERR_BAD_PARAM;
    }

    /* check that locality was generated by us, tolerating either the bare or
     * the "hwloc:"-prefixed form, and point at the first locality token */
    loc1 = pmix_hwloc_locality_payload(locality1);
    loc2 = pmix_hwloc_locality_payload(locality2);
    if (NULL == loc1 || NULL == loc2) {
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    /* the inputs were generated by us, so the operation will
     * succeed unless we hit an unrecognized locality below */
    rc = PMIX_SUCCESS;

    /* start with what we know - they share a node */
    locality = PMIX_LOCALITY_SHARE_NODE;

    set1 = PMIx_Argv_split(loc1, ':');
    set2 = PMIx_Argv_split(loc2, ':');
    /* PMIx_Argv_split drops empty fields, so a payload that is empty or all
     * separators - "hwloc:", "hwloc:::" - splits to NOTHING and hands back a
     * NULL array rather than an empty one. These strings arrive from a host
     * environment's PMIX_LOCALITY_STRING or straight from the caller of
     * PMIx_Get_relative_locality, so that is reachable input, and only the
     * FIRST token was ever screened (by locality_payload, which claims a
     * bare string on its leading type code). Two processes with no locality
     * tokens in common share the node and nothing else, which is the honest
     * answer here. */
    if (NULL == set1 || NULL == set2) {
        PMIx_Argv_free(set1);
        PMIx_Argv_free(set2);
        *loc = locality;
        return PMIX_SUCCESS;
    }
    bit1 = hwloc_bitmap_alloc();
    bit2 = hwloc_bitmap_alloc();

    /* check each matching type */
    for (n1 = 0; NULL != set1[n1]; n1++) {
        /* every token is "<2-letter type code><bitmap>", and the bitmap is
         * read from offset 2 - so a token shorter than that would be read
         * past the end of its own allocation. Only the first token is
         * vouched for by locality_payload; the rest are whatever the string
         * carried */
        if (2 > strlen(set1[n1]) || !pmix_hwloc_cpulist_ok(&set1[n1][2])) {
            rc = PMIX_ERR_BAD_PARAM;
            continue;
        }
        /* convert the location into bitmap */
        hwloc_bitmap_list_sscanf(bit1, &set1[n1][2]);
        /* find the matching type in set2 */
        for (n2 = 0; NULL != set2[n2]; n2++) {
            if (2 > strlen(set2[n2]) || !pmix_hwloc_cpulist_ok(&set2[n2][2])) {
                rc = PMIX_ERR_BAD_PARAM;
                continue;
            }
            if (0 == strncmp(set1[n1], set2[n2], 2)) {
                /* convert the location into bitmap */
                hwloc_bitmap_list_sscanf(bit2, &set2[n2][2]);
                /* see if they intersect */
                if (hwloc_bitmap_intersects(bit1, bit2)) {
                    /* set the corresponding locality bit */
                    if (0 == strncmp(set1[n1], "NM", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_NUMA;
                    } else if (0 == strncmp(set1[n1], "SK", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_PACKAGE;
                    } else if (0 == strncmp(set1[n1], "L3", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_L3CACHE;
                    } else if (0 == strncmp(set1[n1], "L2", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_L2CACHE;
                    } else if (0 == strncmp(set1[n1], "L1", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_L1CACHE;
                    } else if (0 == strncmp(set1[n1], "CR", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_CORE;
                    } else if (0 == strncmp(set1[n1], "HT", 2)) {
                        locality |= PMIX_LOCALITY_SHARE_HWTHREAD;
                    } else {
                        /* should never happen */
                        pmix_output(0, "UNRECOGNIZED LOCALITY %s", set1[n1]);
                        rc = PMIX_ERROR;
                    }
                }
                break;
            }
        }
    }
    PMIx_Argv_free(set1);
    PMIx_Argv_free(set2);
    hwloc_bitmap_free(bit1);
    hwloc_bitmap_free(bit2);
    *loc = locality;
    return rc;
}

pmix_status_t pmix_hwloc_get_cpuset(pmix_cpuset_t *cpuset, pmix_bind_envelope_t ref)
{
    int rc, flag;

    /* reachable from the public PMIx_Get_cpuset with whatever the caller
     * passed, so screen it here rather than dereferencing blind */
    if (NULL == cpuset) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (!pmix_hwloc_source_ok(cpuset->source)) {
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    if (PMIX_CPUBIND_PROCESS == ref) {
        flag = HWLOC_CPUBIND_PROCESS;
    } else if (PMIX_CPUBIND_THREAD == ref) {
        flag = HWLOC_CPUBIND_THREAD;
    } else {
        return PMIX_ERR_BAD_PARAM;
    }

    /* topology acquisition is allowed to fail without being fatal - a server
     * told not to share its topology carries on without one - so the cache
     * can legitimately be empty here, and hwloc dereferences the topology it
     * is handed */
    if (NULL == testcpuset && NULL == pmix_globals.topology.topology) {
        return PMIX_ERR_NOT_AVAILABLE;
    }

    cpuset->bitmap = hwloc_bitmap_alloc();
    if (NULL != testcpuset) {
        rc = hwloc_bitmap_sscanf(cpuset->bitmap, testcpuset);
    } else {
        rc = hwloc_get_cpubind(pmix_globals.topology.topology, cpuset->bitmap, flag);
    }
    if (0 != rc) {
        hwloc_bitmap_free(cpuset->bitmap);
        cpuset->bitmap = NULL;
        return PMIX_ERR_NOT_FOUND;
    }
    if (NULL == cpuset->source) {
        cpuset->source = strdup("hwloc");
    }

    return PMIX_SUCCESS;
}

static hwloc_obj_t dsearch(hwloc_topology_t t, int depth, hwloc_cpuset_t cpuset)
{
    hwloc_obj_t obj;
    unsigned width, w;

    /* get the width of the topology at this depth */
    width = hwloc_get_nbobjs_by_depth(t, depth);
    if (0 == width) {
        return NULL;
    }
    /* scan all objects at this depth to see if
     * the location is under one of them
     */
    for (w = 0; w < width; w++) {
        /* get the object at this depth/index */
        obj = hwloc_get_obj_by_depth(t, depth, w);
        /* if this object doesn't have a cpuset, then ignore it */
        if (NULL == obj->cpuset) {
            continue;
        }
        /* see if the provided cpuset is completely included in this object */
        if (hwloc_bitmap_isincluded(cpuset, obj->cpuset)) {
            return obj;
        }
    }

    return NULL;
}

typedef struct {
    pmix_list_item_t super;
    pmix_device_distance_t dist;
} pmix_devdist_item_t;
static void dvcon(pmix_devdist_item_t *p)
{
    PMIX_DEVICE_DIST_CONSTRUCT(&p->dist);
}
static void dvdes(pmix_devdist_item_t *p)
{
    PMIX_DEVICE_DIST_DESTRUCT(&p->dist);
}
static PMIX_CLASS_INSTANCE(pmix_devdist_item_t, pmix_list_item_t, dvcon, dvdes);

typedef struct {
    hwloc_obj_osdev_type_t hwtype;
    pmix_device_type_t pxtype;
    char *name;
} pmix_type_conversion_t;

static pmix_type_conversion_t table[] = {
    {.hwtype = HWLOC_OBJ_OSDEV_BLOCK, .pxtype = PMIX_DEVTYPE_BLOCK, .name = "BLOCK"},
    {.hwtype = HWLOC_OBJ_OSDEV_GPU, .pxtype = PMIX_DEVTYPE_GPU, .name = "GPU"},
    {.hwtype = HWLOC_OBJ_OSDEV_NETWORK, .pxtype = PMIX_DEVTYPE_NETWORK, .name = "NETWORK"},
    {.hwtype = HWLOC_OBJ_OSDEV_OPENFABRICS, .pxtype = PMIX_DEVTYPE_OPENFABRICS, .name = "OPENFABRICS"},
    {.hwtype = HWLOC_OBJ_OSDEV_DMA, .pxtype = PMIX_DEVTYPE_DMA, .name = "DMA"},
    {.hwtype = HWLOC_OBJ_OSDEV_COPROC, .pxtype = PMIX_DEVTYPE_COPROC, .name = "COPROCESSOR"},
};

static int countcolons(const char *str)
{
    int cnt = 0;
    const char *p;

    p = strchr(str, ':');
    while (NULL != p) {
        ++cnt;
        ++p;
        p = strchr(p, ':');
    }

    return cnt;
}

/* Every step of separation in the CPU tree outweighs any path through the
 * I/O tree, so a distance is stored as (CPU-tree part * this) + I/O hops.
 * The I/O part only ever breaks ties the CPU tree leaves: which host bridge
 * a device hangs off, and how many PCIe switches deep it sits - neither of
 * which the CPU tree can see, because every device under one package or
 * NUMA node reports that same object as its locality.  No PCIe hierarchy
 * comes close to this many levels; the hop count is clamped below it
 * regardless, so the ordering holds even if one did. */
#define PMIX_HWLOC_DIST_IO_SPAN 32

/* The number of parent links from obj up to ancestor, or -1 if ancestor is
 * not above it. */
static int hops_to(hwloc_obj_t obj, hwloc_obj_t ancestor)
{
    int hops = 0;

    while (obj != ancestor) {
        if (NULL == obj) {
            return -1;
        }
        obj = obj->parent;
        ++hops;
    }
    return hops;
}

/* The lowest object that is an ancestor of (or is) both a and b.
 *
 * Not hwloc_get_common_ancestor_obj(): that climbs by comparing depths, and
 * an I/O object has no depth in that order - bridges, PCI devices and OS
 * devices all carry fixed negative "special" depths.  Given two devices at
 * different PCIe nesting, it lifts one side to its host bridge's parent (a
 * positive depth) and then walks the other side up past the root, because
 * every bridge on the way reports the same negative depth. */
static hwloc_obj_t common_ancestor(hwloc_obj_t a, hwloc_obj_t b)
{
    hwloc_obj_t x, y;

    for (x = a; NULL != x; x = x->parent) {
        for (y = b; NULL != y; y = y->parent) {
            if (x == y) {
                return x;
            }
        }
    }
    return NULL;
}

/* Combine the two parts of a distance, reserving UINT16_MAX for "unknown" */
static uint16_t dist_value(unsigned cpupart, int iohops)
{
    unsigned long v;

    if (0 > iohops) {
        iohops = 0;
    } else if (PMIX_HWLOC_DIST_IO_SPAN <= iohops) {
        iohops = PMIX_HWLOC_DIST_IO_SPAN - 1;
    }
    v = (unsigned long) cpupart * PMIX_HWLOC_DIST_IO_SPAN + (unsigned long) iohops;
    if (UINT16_MAX <= v) {
        v = UINT16_MAX - 1;
    }
    return (uint16_t) v;
}

/* Distance from one device to another, both in the same topology.
 *
 * Measured as the path between them.  If they meet inside the I/O tree -
 * the same host bridge - the path never enters the CPU tree, so the CPU
 * part is zero and the answer is the hop count to where they meet.
 * Otherwise the path goes up each device to its locality, then across the
 * CPU tree between the two localities, and that crossing is the part that
 * dominates.  Either way two devices under one host bridge always come out
 * closer than two that are not, since each side of the second path has to
 * climb past the point where the first one turned around. */
static uint16_t device_to_device(const pmix_hwloc_device_t *a,
                                 const pmix_hwloc_device_t *b)
{
    hwloc_obj_t meet;
    int ahops, bhops, cpu;

    if (NULL == a->locality || NULL == b->locality) {
        return UINT16_MAX;
    }
    meet = common_ancestor(a->obj, b->obj);
    if (NULL == meet) {
        return UINT16_MAX;
    }
    if (NULL == meet->cpuset) {
        /* they meet below the CPU tree */
        ahops = hops_to(a->obj, meet);
        bhops = hops_to(b->obj, meet);
        if (0 > ahops || 0 > bhops) {
            return UINT16_MAX;
        }
        return dist_value(0, ahops + bhops);
    }
    ahops = hops_to(a->obj, a->locality);
    bhops = hops_to(b->obj, b->locality);
    /* meet has a cpuset and is above both devices, so it is at or above
     * both localities - each being the nearest such object */
    cpu = hops_to(a->locality, meet);
    if (0 > ahops || 0 > bhops || 0 > cpu || 0 > hops_to(b->locality, meet)) {
        return UINT16_MAX;
    }
    cpu += hops_to(b->locality, meet);
    return dist_value((unsigned) cpu, ahops + bhops);
}

/* The one name a pmix_device_t is resolved by - see the header for why
 * the osname comes first */
static const char *device_name(const pmix_device_t *dev)
{
    if (NULL == dev) {
        return NULL;
    }
    return (NULL != dev->osname) ? dev->osname : dev->uuid;
}

pmix_status_t pmix_hwloc_device_names(const pmix_value_t *val, char ***names)
{
    const pmix_device_t *dev;
    const char *nm;
    size_t n;

    if (NULL == val || NULL == names) {
        return PMIX_ERR_BAD_PARAM;
    }

    switch (val->type) {
        case PMIX_STRING:
            if (NULL == val->data.string) {
                return PMIX_ERR_BAD_PARAM;
            }
            PMIx_Argv_append_nosize(names, val->data.string);
            return PMIX_SUCCESS;

        case PMIX_DEVICE:
            nm = device_name(val->data.device);
            if (NULL == nm) {
                return PMIX_ERR_BAD_PARAM;
            }
            PMIx_Argv_append_nosize(names, nm);
            return PMIX_SUCCESS;

        case PMIX_DATA_ARRAY:
            /* an empty array names nothing - and must not be read as "no
             * device named", which would widen the request to every
             * device on the node */
            if (NULL == val->data.darray || PMIX_DEVICE != val->data.darray->type
                || NULL == val->data.darray->array || 0 == val->data.darray->size) {
                return PMIX_ERR_BAD_PARAM;
            }
            dev = (const pmix_device_t *) val->data.darray->array;
            for (n = 0; n < val->data.darray->size; n++) {
                nm = device_name(&dev[n]);
                if (NULL == nm) {
                    return PMIX_ERR_BAD_PARAM;
                }
                PMIx_Argv_append_nosize(names, nm);
            }
            return PMIX_SUCCESS;

        default:
            return PMIX_ERR_BAD_PARAM;
    }
}

pmix_status_t pmix_hwloc_device_ids_to_strings(const pmix_info_t *info, size_t ninfo,
                                               pmix_info_t **out, size_t *nout)
{
    pmix_info_t *array;
    char **names = NULL;
    size_t n, m, k, count = 0;
    bool convert = false;
    bool isorigin;
    pmix_status_t rc;

    if (NULL == out || NULL == nout) {
        return PMIX_ERR_BAD_PARAM;
    }
    *out = NULL;
    *nout = 0;
    if (NULL == info || 0 == ninfo) {
        return PMIX_SUCCESS;
    }

    /* first pass: validate, and count what the converted array needs */
    for (n = 0; n < ninfo; n++) {
        isorigin = PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_DIST_ORIGIN);
        if (!isorigin && !PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_ID)) {
            ++count;
            continue;
        }
        rc = pmix_hwloc_device_names(&info[n].value, &names);
        m = (NULL == names) ? 0 : (size_t) PMIx_Argv_count(names);
        PMIx_Argv_free(names);
        names = NULL;
        if (PMIX_SUCCESS != rc) {
            return rc;
        }
        if (isorigin && 1 != m) {
            return PMIX_ERR_BAD_PARAM;
        }
        if (PMIX_STRING != info[n].value.type) {
            convert = true;
        }
        count += m;
    }
    if (!convert) {
        return PMIX_SUCCESS;
    }

    /* second pass: build it, keeping the caller's order */
    array = PMIx_Info_create(count);
    if (NULL == array) {
        return PMIX_ERR_NOMEM;
    }
    k = 0;
    for (n = 0; n < ninfo; n++) {
        isorigin = PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_DIST_ORIGIN);
        if (!isorigin && !PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_ID)) {
            rc = PMIx_Info_xfer(&array[k], &info[n]);
            if (PMIX_SUCCESS != rc) {
                PMIx_Info_free(array, count);
                return rc;
            }
            ++k;
            continue;
        }
        /* validated above, so this cannot fail */
        (void) pmix_hwloc_device_names(&info[n].value, &names);
        for (m = 0; NULL != names && NULL != names[m]; m++) {
            PMIX_INFO_LOAD(&array[k], isorigin ? PMIX_DEVICE_DIST_ORIGIN : PMIX_DEVICE_ID,
                           names[m], PMIX_STRING);
            array[k].flags = info[n].flags;
            ++k;
        }
        PMIx_Argv_free(names);
        names = NULL;
    }

    *out = array;
    *nout = count;
    return PMIX_SUCCESS;
}

pmix_status_t pmix_hwloc_compute_distances(pmix_topology_t *topo, pmix_cpuset_t *cpuset,
                                           pmix_info_t info[], size_t ninfo,
                                           pmix_device_distance_t **dist, size_t *ndist)
{
    hwloc_obj_t obj = NULL;
    hwloc_obj_t tgt;
    hwloc_obj_t ancestor;
    hwloc_obj_t pu;
    unsigned dp, depth;
    unsigned maxdist = 0;
    unsigned mindist = UINT_MAX;
    uint16_t dv;
    int iohops;
    pmix_list_t dists;
    pmix_devdist_item_t *d;
    pmix_device_distance_t *array;
    size_t n, dn, k, j, c, nsets = 0;
    unsigned w, width = 0, pudepth = 0;
    pmix_device_type_t type = 0;
    char **devids = NULL;
    char **onames = NULL;
    const char *origin = NULL;
    bool dup;
    /* one enumeration per device the caller named, or a single one of
     * everything of the requested types */
    struct {
        pmix_hwloc_device_t *devs;
        size_t ndevs;
    } *sets = NULL;
    pmix_hwloc_device_t *odev = NULL;
    size_t nodev = 0;
    pmix_status_t rc = PMIX_SUCCESS, prc;

    /* topo->topology is handed to hwloc, which dereferences it, and this is
     * a caller-supplied structure - PMIx_Compute_distances passes a
     * non-NULL topology straight through. Its siblings in this file all
     * screen the inner pointer as well as the outer one */
    if (NULL == topo || NULL == topo->topology
        || NULL == dist || NULL == ndist) {
        return PMIX_ERR_BAD_PARAM;
    }

    if (!pmix_hwloc_source_ok(topo->source)) {
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    /* set default returns */
    *dist = NULL;
    *ndist = 0;

    /* Construct the result list here, before the first failure exit below, so
     * every path out of this function can share the single cleanup block at
     * the bottom. That block is also what releases devids: the argv array
     * assembled from PMIX_DEVICE_ID below used to be freed on no path at all,
     * success included, so every call that named a device leaked it. */
    PMIX_CONSTRUCT(&dists, pmix_list_t);

    /* determine what they want us to look at.  "No directives" is
     * (NULL, 0) or (ptr, 0) indifferently - every other PMIx entry point
     * reads the two the same way. */
    if (NULL != info) {
        for (n = 0; n < ninfo; n++) {
            if (PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_TYPE)) {
                /* the type tag says which union member holds the value.
                 * pmix_device_type_t is a uint64_t, so a caller who
                 * loaded it as one has handed us the same bits; anything
                 * else is not a device type at all */
                if (PMIX_DEVTYPE == info[n].value.type) {
                    type |= info[n].value.data.devtype;
                } else if (PMIX_UINT64 == info[n].value.type) {
                    type |= info[n].value.data.uint64;
                } else {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto cleanup;
                }
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_ID)) {
                /* a name, a pmix_device_t, or the array of them a process
                 * is given as its assignment - each device is one name */
                rc = pmix_hwloc_device_names(&info[n].value, &devids);
                if (PMIX_SUCCESS != rc) {
                    goto cleanup;
                }
            } else if (PMIX_CHECK_KEY(&info[n], PMIX_DEVICE_DIST_ORIGIN)) {
                /* the same forms, but they must come to exactly one
                 * device: distances are measured from a single place */
                PMIx_Argv_free(onames);
                onames = NULL;
                rc = pmix_hwloc_device_names(&info[n].value, &onames);
                if (PMIX_SUCCESS != rc) {
                    goto cleanup;
                }
                if (1 != PMIx_Argv_count(onames)) {
                    rc = PMIX_ERR_BAD_PARAM;
                    goto cleanup;
                }
                origin = onames[0];
            }
        }
    }
    if (0 == type && NULL == devids) {
        /* The devices a process communicates through - which is what asking
         * "how far away is it?" is normally about.  Block and DMA devices
         * are deliberately not in the default: this function has never
         * reported a distance for one, and a caller that wants them can ask
         * by naming the type.  Coprocessors ARE included, because that is
         * where a vendor labels a GPU's compute node ("cuda0"), and leaving
         * them out lost every GPU on a machine whose backend was loaded.
         *
         * A caller who named a device but no type gets every type instead
         * - PMIX_DEVICE_ID is a selector in its own right, and narrowing the
         * type set behind it would make a named block device vanish. */
        type = PMIX_DEVTYPE_NETWORK | PMIX_DEVTYPE_OPENFABRICS
               | PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_COPROC;
    }

    /* Measured from a process location, the cpuset is required and is ours
     * to vet.  Measured from a device, it plays no part - which is what
     * lets a caller with no binding at all ask the question. */
    if (NULL == origin) {
        if (NULL == cpuset || NULL == cpuset->bitmap) {
            rc = PMIX_ERR_BAD_PARAM;
            goto cleanup;
        }
        if (!pmix_hwloc_source_ok(cpuset->source)) {
            rc = PMIX_ERR_TAKE_NEXT_OPTION;
            goto cleanup;
        }
    }

    /* find the max depth of this topology */
    depth = hwloc_topology_get_depth(topo->topology);

    if (NULL != origin) {
        /* The origin is named the way a device is named anywhere else in
         * PMIx - osname, uuid, vendor identity or PCI bus id - so resolve
         * it through the same enumerator, across every type */
        prc = pmix_hwloc_get_devices(topo, pmix_globals.hostname, PMIX_DEVTYPE_UNKNOWN,
                                     origin, &odev, &nodev);
        if (PMIX_SUCCESS != prc) {
            rc = prc;
            goto cleanup;
        }
        if (0 == nodev) {
            pmix_output_verbose(2, pmix_hwloc_output,
                                "compute_distances: origin device %s not found", origin);
            rc = PMIX_ERR_NOT_FOUND;
            goto cleanup;
        }
        if (1 < nodev) {
            /* a name that fits two devices does not say where to measure
             * from, and picking one would be a guess */
            pmix_output_verbose(2, pmix_hwloc_output,
                                "compute_distances: origin device %s is ambiguous", origin);
            rc = PMIX_ERR_BAD_PARAM;
            goto cleanup;
        }
    } else {
        /* get the lowest object that completely covers the cpuset */
        for (dp = 1; dp < depth; dp++) {
            tgt = dsearch(topo->topology, dp, cpuset->bitmap);
            if (NULL == tgt) {
                /* nothing found at that depth, so we are done */
                break;
            }
            obj = tgt;
        }
        if (NULL == obj) {
            /* only the entire machine covers this cpuset - typically,
             * this means we are in some odd container where every
             * PU is in its own package. There is nothing useful
             * that can be done here */
            rc = PMIX_ERR_NOT_AVAILABLE;
            goto cleanup;
        }

        /* get the PU depth */
        pudepth = (unsigned) hwloc_get_type_depth(topo->topology, HWLOC_OBJ_PU);
        width = hwloc_get_nbobjs_by_depth(topo->topology, pudepth);
    }

    /* Enumerate the devices, then measure each one.
     *
     * The enumeration is pmix_hwloc_get_devices()' job rather than a second
     * walk written here.  These two answers are handed to the same
     * application - one says which devices exist, the other how far away
     * they are - so a device the two disagree about, in name or in
     * existence, is worse than either answer alone.  Sharing the enumerator
     * is what makes them agree by construction: it is also what gives this
     * function per-PCI-function dedup (a GPU exposing a card node, a render
     * node and a vendor node is one device, not three) and a deterministic
     * order.
     *
     * The enumerator takes one name, so a caller naming several devices
     * gets one enumeration per name.  Filtering a single enumeration by the
     * first name, as this once did, returned only the first device.
     *
     * pmix_globals.hostname is the right node here, and is the only place in
     * the tree where that is true by construction: distances are measured
     * against a cpuset or a device of this machine, so the topology being
     * read can only be the local one. */
    nsets = (NULL == devids) ? 1 : (size_t) PMIx_Argv_count(devids);
    sets = pmix_calloc(nsets, sizeof(*sets));
    if (NULL == sets) {
        nsets = 0;
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    for (c = 0; c < nsets; c++) {
        prc = pmix_hwloc_get_devices(topo, pmix_globals.hostname, type,
                                     (NULL == devids) ? NULL : devids[c],
                                     &sets[c].devs, &sets[c].ndevs);
        if (PMIX_SUCCESS != prc) {
            rc = prc;
            goto cleanup;
        }
    }

    for (c = 0; c < nsets; c++) {
        for (k = 0; k < sets[c].ndevs; k++) {
            /* two names for one device - "mlx5_0" and "ib0" - report it once */
            dup = false;
            for (dn = 0; dn < c && !dup; dn++) {
                for (j = 0; j < sets[dn].ndevs; j++) {
                    if (sets[dn].devs[j].obj == sets[c].devs[k].obj) {
                        dup = true;
                        break;
                    }
                }
            }
            if (dup) {
                continue;
            }

            d = PMIX_NEW(pmix_devdist_item_t);
            pmix_list_append(&dists, &d->super);
            d->dist.type = sets[c].devs[k].dev.type;
            d->dist.uuid = strdup(sets[c].devs[k].dev.uuid);
            d->dist.osname = strdup(sets[c].devs[k].dev.osname);

            if (NULL != odev) {
                dv = device_to_device(&odev[0], &sets[c].devs[k]);
                d->dist.mindist = dv;
                d->dist.maxdist = dv;
                continue;
            }

            tgt = sets[c].devs[k].locality;
            if (NULL == tgt) {
                /* nothing in the topology is local to it */
                d->dist.mindist = UINT16_MAX;
                d->dist.maxdist = UINT16_MAX;
                continue;
            }
            /* the device's position below its locality is the same from
             * every PU, so it only has to be measured once */
            iohops = hops_to(sets[c].devs[k].obj, tgt);

            /* Loop over the PUs the process is bound to, measuring each one's
             * distance to this device.
             *
             * The min/max pair exists precisely because a process may be bound
             * to more than one location and those locations may sit at
             * different distances from the device - that is what
             * pmix_device_distance_t(5) says the two fields are for.  So the
             * ancestor has to be taken between THIS PU and the device. */
            maxdist = 0;
            mindist = UINT_MAX;
            for (w = 0; w < width; w++) {
                pu = hwloc_get_obj_by_depth(topo->topology, pudepth, w);
                if (NULL == pu || NULL == pu->cpuset
                    || !hwloc_bitmap_intersects(pu->cpuset, cpuset->bitmap)) {
                    continue;
                }
                ancestor = hwloc_get_common_ancestor_obj(topo->topology, pu, tgt);
                if (NULL == ancestor) {
                    /* shouldn't happen - consider this an error condition */
                    rc = PMIX_ERROR;
                    goto cleanup;
                }
                if (0 == ancestor->depth) {
                    /* we only share the machine - need to do something more
                     * to compute the distance. This can, however, get a little
                     * hairy as there is no good measure of package-to-package
                     * distance - it is all typically given in terms of NUMA
                     * domains, which is no longer a valid way of looking at
                     * locations due to overlapping domains. For now, we will
                     * just take the depth of this location and add the depth
                     * of the topology to ensure it sorts further away than
                     * anything that shares an ancestor below the machine
                     * (those are all < depth) */
                    dp = pu->depth + depth;
                } else {
                    /* the depth value can be used as an indicator of relative
                     * locality - the higher the value, the closer the device.
                     * We invert the pyramid to set the dist to be closer for
                     * smaller values */
                    dp = depth - ancestor->depth;
                }
                if (mindist > dp) {
                    mindist = dp;
                }
                if (maxdist < dp) {
                    maxdist = dp;
                }
            }
            if (UINT_MAX == mindist) {
                /* no location in the cpuset lies in this topology, so we
                 * measured nothing. Report the documented "distance is
                 * unknown" sentinel in BOTH fields - leaving maxdist at 0
                 * claimed the device was as close as possible while
                 * mindist said it was unknown, and min > max besides. */
                d->dist.mindist = UINT16_MAX;
                d->dist.maxdist = UINT16_MAX;
            } else {
                d->dist.mindist = dist_value(mindist, iohops);
                d->dist.maxdist = dist_value(maxdist, iohops);
            }
        }
    }
    /* create the return array */
    n = pmix_list_get_size(&dists);
    if (0 == n) {
        /* no devices found */
        rc = PMIX_ERR_NOT_FOUND;
        goto cleanup;
    }
    PMIX_DEVICE_DIST_CREATE(array, n);
    if (PMIX_UNLIKELY(NULL == array)) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }
    /* claim the entries only once they exist - the count is set ahead of
     * the array below, so a failure here has to leave it at the zero the
     * default returns established, not at a size nothing backs */
    *ndist = n;
    n = 0;
    PMIX_LIST_FOREACH (d, &dists, pmix_devdist_item_t) {
        array[n].uuid = strdup(d->dist.uuid);
        array[n].osname = strdup(d->dist.osname);
        array[n].type = d->dist.type;
        array[n].mindist = d->dist.mindist;
        array[n].maxdist = d->dist.maxdist;
        ++n;
    }
    *dist = array;

cleanup:
    PMIX_LIST_DESTRUCT(&dists);
    if (NULL != sets) {
        for (c = 0; c < nsets; c++) {
            if (NULL != sets[c].devs) {
                pmix_hwloc_release_devices(sets[c].devs, sets[c].ndevs);
            }
        }
        free(sets);
    }
    if (NULL != odev) {
        pmix_hwloc_release_devices(odev, nodev);
    }
    if (NULL != devids) {
        PMIx_Argv_free(devids);
    }
    if (NULL != onames) {
        PMIx_Argv_free(onames);
    }
    return rc;
}

/* ---------------------------------------------------------------------
 * Device enumeration
 * --------------------------------------------------------------------- */

/* The vendor compute backends hwloc knows how to label.  An OS device
 * carrying one of these is unambiguously a compute device: it is the
 * runtime's own view of the card rather than a display node that happens to
 * sit on the same PCI function. */
static bool osdev_is_compute_backend(hwloc_obj_t osdev)
{
    const char *backend;

    if (HWLOC_OBJ_OSDEV_COPROC == osdev->attr->osdev.type) {
        return true;
    }
    backend = hwloc_obj_get_info_by_name(osdev, "Backend");
    if (NULL == backend) {
        return false;
    }
    return (0 == strcasecmp(backend, "CUDA")
            || 0 == strcasecmp(backend, "NVML")
            || 0 == strcasecmp(backend, "RSMI")
            || 0 == strcasecmp(backend, "LevelZero")
            || 0 == strcasecmp(backend, "OpenCL"));
}

static bool osdev_is_render_node(hwloc_obj_t osdev)
{
    return (NULL != osdev->name && 0 == strncasecmp(osdev->name, "renderD", 7));
}

/* The info key each vendor's hwloc backend records its device identity
 * under: NVML writes NVIDIAUUID, RSMI writes AMDUUID, Level Zero writes
 * LevelZeroUUID.  There is no generic spelling to fall back on, which is
 * why this is a table rather than a rule.
 *
 * Deliberately not BXIUUID, which hwloc also writes: that is a network
 * interconnect, and this is about naming a device to the vendor runtime
 * that will compute on it. */
static const struct {
    const char *key;
    const char *vendor;
} vendor_id_keys[] = {
    {"NVIDIAUUID", "NVIDIA"},
    {"AMDUUID", "AMD"},
    {"LevelZeroUUID", "INTEL"},
    {NULL, NULL}
};

/* The vendor's identifier for the device this OS device belongs to, or NULL.
 *
 * Scanned across the whole PCI function rather than read off the given OS
 * device, because the two are routinely different objects: a topology with
 * both the CUDA and NVML backends loaded exposes "cuda0" and "nvml0" on one
 * function, get_devices() names the function by the first vendor compute
 * node it meets - "cuda0" - and the uuid is on "nvml0".  Reading only the
 * named device would report "no identity" on precisely the machines that
 * have one. */
static bool vendor_id_read(hwloc_obj_t osdev, char **id, char **vendor)
{
    const char *val;
    unsigned k;

    for (k = 0; NULL != vendor_id_keys[k].key; k++) {
        val = hwloc_obj_get_info_by_name(osdev, vendor_id_keys[k].key);
        if (NULL != val) {
            *id = strdup(val);
            *vendor = strdup(vendor_id_keys[k].vendor);
            return true;
        }
    }
    return false;
}

static void vendor_id_of(hwloc_obj_t osdev, hwloc_obj_t pci,
                         char **id, char **vendor)
{
    hwloc_obj_t child;

    *id = NULL;
    *vendor = NULL;

    if (NULL != osdev && vendor_id_read(osdev, id, vendor)) {
        return;
    }
    if (NULL == pci) {
        return;
    }
    /* the function itself carries the identity when it was read from the
     * driver rather than recorded by a vendor backend - see
     * pmix_hwloc_add_driver_identities() */
    if (vendor_id_read(pci, id, vendor)) {
        return;
    }
    for (child = pci->io_first_child; NULL != child; child = child->next_sibling) {
        if (HWLOC_OBJ_OS_DEVICE != child->type) {
            continue;
        }
        if (vendor_id_read(child, id, vendor)) {
            return;
        }
    }
}

/* Read the UUID the NVIDIA driver reports for the GPU at "busid" into
 * "uuid" (of "len" bytes).  The driver publishes one file per GPU,
 * <root>/driver/nvidia/gpus/<busid>/information, as "Label: value" lines,
 * one of which is "GPU UUID".  That is the identity NVML reports and
 * CUDA_VISIBLE_DEVICES accepts.
 *
 * Only a well-formed identity is accepted: "GPU-" followed by hex digits and
 * dashes.  The driver fills the line in only once the GPU is initialized,
 * and before that it prints the same shape with every digit a '?'; naming
 * that to CUDA would select nothing. */
static bool nvidia_driver_uuid(const char *root, const char *busid,
                               char *uuid, size_t len)
{
    char path[PMIX_PATH_MAX], line[256];
    const char *val;
    size_t n, end;
    bool found = false;
    FILE *fp;

    if (0 > snprintf(path, sizeof(path), "%s/driver/nvidia/gpus/%s/information",
                     root, busid)
        || sizeof(path) <= strlen(path)) {
        return false;
    }
    fp = fopen(path, "r");
    if (NULL == fp) {
        return false;
    }
    while (!found && NULL != fgets(line, sizeof(line), fp)) {
        if (0 != strncmp(line, "GPU UUID:", strlen("GPU UUID:"))) {
            continue;
        }
        val = line + strlen("GPU UUID:");
        while (' ' == *val || '\t' == *val) {
            ++val;
        }
        end = strlen(val);
        while (0 < end && isspace((unsigned char) val[end - 1])) {
            --end;
        }
        if (end <= strlen("GPU-") || end >= len || 0 != strncmp(val, "GPU-", strlen("GPU-"))) {
            break;
        }
        for (n = strlen("GPU-"); n < end; n++) {
            if (!isxdigit((unsigned char) val[n]) && '-' != val[n]) {
                break;
            }
        }
        if (n == end) {
            memcpy(uuid, val, end);
            uuid[end] = '\0';
            found = true;
        }
        /* only one line can carry it */
        break;
    }
    fclose(fp);
    return found;
}

unsigned pmix_hwloc_add_driver_identities(hwloc_topology_t topo, const char *root)
{
    hwloc_obj_t pci, child;
    char busid[32], uuid[128];
    bool known;
    unsigned k, added = 0;

    if (NULL == topo) {
        return 0;
    }
    if (NULL == root) {
        root = "/proc";
    }
    for (pci = hwloc_get_next_pcidev(topo, NULL); NULL != pci;
         pci = hwloc_get_next_pcidev(topo, pci)) {
        /* an NVIDIA display-class function - VGA, 3D controller, or other */
        if (0x10de != pci->attr->pcidev.vendor_id
            || 0x03 != (pci->attr->pcidev.class_id >> 8)) {
            continue;
        }
        /* a vendor backend that recorded an identity is the authority, and
         * one recorded already is not recorded twice */
        known = false;
        for (k = 0; !known && NULL != vendor_id_keys[k].key; k++) {
            known = (NULL != hwloc_obj_get_info_by_name(pci, vendor_id_keys[k].key));
        }
        for (child = pci->io_first_child; !known && NULL != child;
             child = child->next_sibling) {
            if (HWLOC_OBJ_OS_DEVICE != child->type) {
                continue;
            }
            for (k = 0; !known && NULL != vendor_id_keys[k].key; k++) {
                known = (NULL != hwloc_obj_get_info_by_name(child, vendor_id_keys[k].key));
            }
        }
        if (known) {
            continue;
        }
        snprintf(busid, sizeof(busid), "%04x:%02x:%02x.%01x",
                 pci->attr->pcidev.domain, pci->attr->pcidev.bus,
                 pci->attr->pcidev.dev, pci->attr->pcidev.func);
        if (!nvidia_driver_uuid(root, busid, uuid, sizeof(uuid))) {
            pmix_output_verbose(5, pmix_hwloc_output,
                                "%s:%s no driver identity for %s", __FILE__, __func__, busid);
            continue;
        }
        if (0 != hwloc_obj_add_info(pci, "NVIDIAUUID", uuid)) {
            continue;
        }
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s %s is %s (from the driver)", __FILE__, __func__,
                            busid, uuid);
        ++added;
    }
    return added;
}

/* Is this OS device a Level Zero *root* device - one of the devices
 * zeDeviceGet would report - as opposed to a tile hanging off one?  hwloc
 * records the driver's own two-part numbering on a root device only; a
 * sub-device carries its tile number instead. */
static const char *levelzero_ordinal(hwloc_obj_t osdev)
{
    if (HWLOC_OBJ_OS_DEVICE != osdev->type) {
        return NULL;
    }
    return hwloc_obj_get_info_by_name(osdev, "LevelZeroDriverDeviceIndex");
}

/* Does this Level Zero root device report tiles? */
static bool levelzero_has_tiles(hwloc_obj_t osdev)
{
    hwloc_obj_t child;
    const char *nsub;

    nsub = hwloc_obj_get_info_by_name(osdev, "LevelZeroSubdevices");
    if (NULL != nsub && 0 != strcmp(nsub, "0")) {
        return true;
    }
    for (child = osdev->io_first_child; NULL != child; child = child->next_sibling) {
        if (HWLOC_OBJ_OS_DEVICE == child->type
            && NULL != hwloc_obj_get_info_by_name(child, "LevelZeroSubdeviceID")) {
            return true;
        }
    }
    return false;
}

/* Add the ordinal of one Level Zero root device to a growing mask.
 *
 * Returns false if the device is behind a driver other than the first,
 * which cannot be expressed at all: an ordinal in ZE_AFFINITY_MASK is
 * relative to a driver the variable has no way to name, so a value written
 * for a second driver's device would select the first driver's device of
 * that number.  Naming the wrong GPU is worse than naming none. */
static bool levelzero_add_ordinal(hwloc_obj_t osdev, char ***ords)
{
    const char *idx, *drv;

    idx = levelzero_ordinal(osdev);
    if (NULL == idx) {
        return true;
    }
    drv = hwloc_obj_get_info_by_name(osdev, "LevelZeroDriverIndex");
    if (NULL == drv || 0 != strcmp(drv, "0")) {
        return false;
    }
    PMIx_Argv_append_nosize(ords, idx);
    return true;
}

/* What to write in ZE_AFFINITY_MASK to name the Intel GPU on this PCI
 * function, or NULL if it cannot be said.
 *
 * Every Level Zero root device on the function is named, not just one, and
 * that is what makes the result mean "this card" under either device
 * hierarchy model rather than under whichever one PMIx assumed.  Under
 * COMPOSITE a card is one root device, so the mask is one ordinal and the
 * process gets the card with its tiles as sub-devices.  Under FLAT the
 * card's tiles are themselves root devices sharing the one PCI function,
 * so the mask is their two ordinals - which is the same hardware, said the
 * way that model requires.
 *
 * The ordinals are the driver's own, recorded by hwloc when it called
 * zeDeviceGet, so this is reading an enumeration rather than predicting
 * one.  What it cannot read is the model that enumeration ran under; see
 * pmix_hwloc_levelzero_hierarchy(). */
static char *levelzero_selector(hwloc_obj_t osdev, hwloc_obj_t pci)
{
    hwloc_obj_t child;
    char **ords = NULL;
    char *val;

    if (NULL == pci) {
        if (!levelzero_add_ordinal(osdev, &ords)) {
            PMIx_Argv_free(ords);
            return NULL;
        }
    } else {
        for (child = pci->io_first_child; NULL != child; child = child->next_sibling) {
            if (!levelzero_add_ordinal(child, &ords)) {
                PMIx_Argv_free(ords);
                return NULL;
            }
        }
    }
    if (NULL == ords) {
        return NULL;
    }
    val = PMIx_Argv_join(ords, ',');
    PMIx_Argv_free(ords);
    return val;
}

/* Parse exactly "len" hex digits at s into *val. */
static bool amd_hex(const char *s, size_t len, uint64_t *val)
{
    size_t i;
    int d;

    *val = 0;
    for (i = 0; i < len; i++) {
        if (s[i] >= '0' && s[i] <= '9') {
            d = s[i] - '0';
        } else if (s[i] >= 'a' && s[i] <= 'f') {
            d = s[i] - 'a' + 10;
        } else if (s[i] >= 'A' && s[i] <= 'F') {
            d = s[i] - 'A' + 10;
        } else {
            return false;
        }
        *val = (*val << 4) | (uint64_t) d;
    }
    return true;
}

/* The 64-bit unique id ROCm names an AMD GPU by, read back out of the
 * identity hwloc recorded for it, or 0 if that identity is in no form
 * known to carry it.  *partition is the partition index the identity
 * records, or 0xff where it records none.
 *
 * The id itself is the one the kernel driver reports - amdgpu's
 * unique_id, which KFD reports as the node's unique_id too - but hwloc
 * writes it in whichever form the library it read it through returns:
 *
 *   - its RSMI path writes "%llx" of rsmi_dev_unique_id_get(): bare hex,
 *     with no leading zeros;
 *   - its AMD SMI path (hwloc 2.15 and later, where built with AMD SMI)
 *     writes amdsmi_get_gpu_device_uuid(), a UUID of the form
 *     "AAPPDDDD-0000-1000-80BB-CCCCEEEEEEEE": AA is byte 7 of the id, PP
 *     the partition index, DDDD the PCI device id, BB byte 6, CCCC bytes
 *     5-4 and EEEEEEEE bytes 3-0 (amdsmi_uuid_gen() in amd_smi_uuid.cc);
 *   - "GPU-<hex>", the form rocminfo prints, is accepted as well.
 *
 * Anything else returns 0, and so does an id of 0, which ROCm reports for
 * a device with no valid unique id and which no device can be selected
 * by. */
static uint64_t amd_unique_id(const char *id, unsigned *partition)
{
    uint64_t b7, part, b6, b54, b30;
    size_t len;
    uint64_t val;

    *partition = 0xff;
    if (NULL == id) {
        return 0;
    }
    if (0 == strncasecmp(id, "GPU-", 4)) {
        id += 4;
    }
    len = strlen(id);
    if (0 < len && len <= 16) {
        return amd_hex(id, len, &val) ? val : 0;
    }
    if (36 != len || '-' != id[8] || '-' != id[13] || '-' != id[18] || '-' != id[23]
        || 0 != strncmp(&id[9], "0000", 4) || '1' != id[14]
        || 0 != strncmp(&id[15], "000", 3) || 0 != strncmp(&id[19], "80", 2)) {
        return 0;
    }
    if (!amd_hex(&id[0], 2, &b7) || !amd_hex(&id[2], 2, &part)
        || !amd_hex(&id[4], 4, &val) || !amd_hex(&id[21], 2, &b6)
        || !amd_hex(&id[24], 4, &b54) || !amd_hex(&id[28], 8, &b30)) {
        return 0;
    }
    *partition = (unsigned) part;
    return (b7 << 56) | (b6 << 48) | (b54 << 32) | b30;
}

/* What to write in ROCR_VISIBLE_DEVICES to name this AMD GPU, or NULL if
 * it cannot be said.
 *
 * ROCm's filter (RvdFilter in ROCR's amd_filter_device.cpp) uppercases
 * each entry, treats one beginning with 'G' as a prefix of
 * "GPU-%016llX" of a device's unique id, and parses anything else as a
 * device index; the first entry that matches nothing ENDS the list, and
 * only the devices before it are visible.  So hwloc's identity cannot be
 * written as it stands - in either of its forms it parses as neither, and
 * a process given it sees no GPU at all.  Hence the id is re-spelled in
 * the one form ROCm compares against.
 *
 * Two cases are declined rather than guessed at, because an unset
 * variable leaves every GPU visible and a wrong one leaves none:
 *
 *   - an identity recording a partition other than the first.  A
 *     partitioned GPU's partitions are KFD nodes of their own, each
 *     reporting the unique id of its first XCD, while the id hwloc read
 *     is the whole device's; nothing here can say which partition's id
 *     ROCm will compare against.
 *   - an id that more than one GPU on this node reports, which is how a
 *     partitioned GPU appears when its identity records no partition (the
 *     RSMI form) or the first one.  Selected by that id, ROCm would match
 *     none of the partitions. */
static char *amd_selector(hwloc_topology_t topology, const char *vendor_id)
{
    hwloc_obj_t od = NULL;
    uint64_t uid, other;
    unsigned part, opart, nsame = 0;
    const char *val;
    char *sel = NULL;

    uid = amd_unique_id(vendor_id, &part);
    if (0 == uid || (0 != part && 0xff != part)) {
        return NULL;
    }
    while (NULL != (od = hwloc_get_next_osdev(topology, od))) {
        val = hwloc_obj_get_info_by_name(od, "AMDUUID");
        if (NULL == val) {
            continue;
        }
        other = amd_unique_id(val, &opart);
        if (other == uid && 1 < ++nsame) {
            return NULL;
        }
    }
    if (0 > pmix_asprintf(&sel, "GPU-%016" PRIX64, uid)) {
        return NULL;
    }
    return sel;
}

/* The string that names this device to its vendor's device-selection
 * variable.  See the note on pmix_hwloc_device_t.selector. */
static char *device_selector(hwloc_topology_t topology, hwloc_obj_t osdev, hwloc_obj_t pci,
                             const char *vendor, const char *vendor_id)
{
    /* A NIC is named by the name it already has.  UCX_NET_DEVICES,
     * NCCL_IB_HCA and FI_VERBS_DEVICE_NAME all take the OS device name, so
     * there is nothing to translate and - unlike a GPU's - nothing that can
     * be absent: the name is how hwloc reported the device in the first
     * place.  Which name that is for a function presenting two of them is
     * settled by osdev_preferred() above, before this is ever reached. */
    if (NULL != osdev && HWLOC_OBJ_OS_DEVICE == osdev->type
        && (HWLOC_OBJ_OSDEV_OPENFABRICS == osdev->attr->osdev.type
            || HWLOC_OBJ_OSDEV_NETWORK == osdev->attr->osdev.type)) {
        return (NULL == osdev->name) ? NULL : strdup(osdev->name);
    }
    if (NULL == vendor) {
        return NULL;
    }
    if (0 == strcasecmp(vendor, "INTEL")) {
        return levelzero_selector(osdev, pci);
    }
    /* CUDA_VISIBLE_DEVICES and ROCR_VISIBLE_DEVICES both accept the
     * vendor's own identity, which is why it is preferred over the index
     * form they also take: an identity does not depend on an ordering PMIx
     * would have to reproduce.  CUDA takes NVML's "GPU-<uuid>" as hwloc
     * records it; ROCm takes its own spelling of the id, not hwloc's */
    if (NULL == vendor_id) {
        return NULL;
    }
    if (0 == strcasecmp(vendor, "AMD")) {
        return amd_selector(topology, vendor_id);
    }
    return strdup(vendor_id);
}

/* The PCI function an OS device hangs off, or NULL if it has none. */
static hwloc_obj_t pci_ancestor(hwloc_obj_t osdev)
{
    hwloc_obj_t p;

    for (p = osdev->parent; NULL != p; p = p->parent) {
        if (HWLOC_OBJ_PCI_DEVICE == p->type) {
            return p;
        }
        if (HWLOC_OBJ_BRIDGE != p->type && HWLOC_OBJ_OS_DEVICE != p->type) {
            /* climbed out of the I/O subtree without finding one */
            break;
        }
    }
    return NULL;
}

/* Whether a display-class device is one an application can compute on.
 *
 * hwloc reports a plain display adapter - a BMC's VGA controller, say -
 * with the same osdev type as a GPU, and on a machine whose topology was
 * gathered without the vendor backends there is no "cuda0" to tell them
 * apart.  Two rules decide it, applied together rather than as a ladder:
 *
 *   1. the function carries a vendor compute node (cuda0, rsmi0, ze0, ...)
 *      or a coprocessor OS device;
 *   2. the function is PCI class 03xx - a display controller - and exposes
 *      a DRM *render* node.  A render node is what makes a display device
 *      usable for compute; a management controller has only a card node.
 *
 * They are a union rather than a priority ladder because a mixed-vendor
 * node can carry one card whose backend is loaded and one whose is not, and
 * a ladder that stopped at rule 1 would report only the first.
 */
static bool is_compute_gpu(hwloc_obj_t osdev, hwloc_obj_t pci)
{
    hwloc_obj_t child;
    bool has_render = false;

    if (NULL == pci) {
        /* no function to group by - judge the OS device on its own */
        return osdev_is_compute_backend(osdev);
    }
    for (child = pci->io_first_child; NULL != child; child = child->next_sibling) {
        if (HWLOC_OBJ_OS_DEVICE != child->type) {
            continue;
        }
        if (osdev_is_compute_backend(child)) {
            return true;
        }
        if (osdev_is_render_node(child)) {
            has_render = true;
        }
    }
    return (has_render && 0x03 == (pci->attr->pcidev.class_id >> 8));
}

/* Is this the CXI device of a Slingshot NIC, rather than its interface?
 *
 * hwloc 2.14 and later report a Cassini NIC twice on one PCI function: the
 * network interface ("hsn0") and the CXI device ("cxi0") from
 * /sys/class/cxi, both as network OS devices and both with the subtype
 * "Slingshot".  The CXI device is told apart by the attributes hwloc reads
 * from that class and records on it alone - the Cassini version and the
 * NID.  Decided by those rather than by the name, so a site that renames
 * its interfaces cannot make one look like the other.  An hwloc older than
 * 2.14 has no CXI device at all, and this is never true. */
static bool osdev_is_cxi(hwloc_obj_t osdev)
{
    if (HWLOC_OBJ_OSDEV_NETWORK != osdev->attr->osdev.type
        || NULL == osdev->subtype || 0 != strcasecmp(osdev->subtype, "Slingshot")) {
        return false;
    }
    return (NULL != hwloc_obj_get_info_by_name(osdev, "CassiniVersion")
            || NULL != hwloc_obj_get_info_by_name(osdev, "NID"));
}

/* Which of two OS devices on one function should name it.  A vendor compute
 * node is the most useful name and the one an application is most likely to
 * recognize; a render node beats a card node (which is what PMIx has always
 * skipped); otherwise keep what we have, so the result follows hwloc's own
 * order and stays deterministic. */
static bool osdev_preferred(hwloc_obj_t candidate, hwloc_obj_t incumbent)
{
    if (osdev_is_compute_backend(candidate)) {
        return !osdev_is_compute_backend(incumbent);
    }
    if (osdev_is_compute_backend(incumbent)) {
        return false;
    }
    if (osdev_is_render_node(candidate)) {
        return !osdev_is_render_node(incumbent);
    }
    /* One HCA function is both an OpenFabrics device ("mlx5_0") and a
     * network interface ("ib0").  The OpenFabrics name is the one the
     * fabric libraries' device-selection variables accept - UCX_NET_DEVICES,
     * NCCL_IB_HCA, FI_VERBS_DEVICE_NAME - and the interface name is accepted
     * by none of them, so which of the two names the function decides
     * whether an assignment against it can be acted on at all.  Left to
     * hwloc's iteration order that was a coin flip. */
    if (HWLOC_OBJ_OSDEV_OPENFABRICS == candidate->attr->osdev.type
        && HWLOC_OBJ_OSDEV_NETWORK == incumbent->attr->osdev.type) {
        return true;
    }
    /* The same choice for a Slingshot NIC, between "hsn0" and "cxi0".  The
     * CXI provider's device-selection variable, FI_CXI_DEVICE_NAME, takes
     * only names of the form cxiN and refuses anything else, so here the
     * wrong name is not a narrower selection but a provider that will not
     * start.  Both are network devices, so without this the order hwloc
     * listed them in decided it. */
    if (osdev_is_cxi(candidate)) {
        return !osdev_is_cxi(incumbent);
    }
    return false;
}

/* Does this GUID string, as hwloc recorded it, carry an identity?  hwloc
 * copies the sysfs value through, so an all-zero GUID arrives as
 * "0000:0000:0000:0000" rather than as an absent attribute. */
static bool guid_is_set(const char *guid)
{
    const char *p;

    if (NULL == guid) {
        return false;
    }
    for (p = guid; '\0' != *p; p++) {
        if ('0' != *p && ':' != *p) {
            return true;
        }
    }
    return false;
}

/* Build the uuid PMIx reports for a device.  An application correlates the
 * device it was given against the ones it can see, so this grammar must not
 * vary between the paths that produce it - hence one function.  Returns
 * PMIX_ERR_TAKE_NEXT_OPTION for a device type that has no uuid form, which
 * the caller reads as "not a device I can report".
 *
 * "hostname" is the node this topology describes and is supplied by the
 * caller rather than read from pmix_globals: it names the node the device
 * lives on, not the node this code is running on, and those are the same
 * thing only when the topology is the local one.  See the note on
 * pmix_hwloc_get_devices() in the header.
 *
 * "osdev" is NULL for a GPU that hwloc reported as a PCI function with no
 * OS device on it (see pmix_hwloc_get_devices()).  Such a device is named
 * by its PCI bus id, so its uuid is the GPU form with the bus id where the
 * OS name would be - the same grammar as every other GPU, so a consumer
 * parsing "gpu://<node>::<name>" needs no second case. */
static pmix_status_t gpu_uuid(const char *hostname, const char *name, char **uuid)
{
    pmix_asprintf(uuid, "gpu://%s::%s", hostname, name);
    return (NULL == *uuid) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
}

static pmix_status_t build_device_uuid(hwloc_obj_t osdev, hwloc_obj_t pci,
                                       const char *hostname, char **uuid)
{
    unsigned i;
    char *addr = NULL, *ngid = NULL, *sgid = NULL;
    char busid[32];
    int cnt;

    *uuid = NULL;

    if (NULL == osdev) {
        if (NULL == pci) {
            return PMIX_ERR_BAD_PARAM;
        }
        snprintf(busid, sizeof(busid), "%04x:%02x:%02x.%01x",
                 pci->attr->pcidev.domain, pci->attr->pcidev.bus,
                 pci->attr->pcidev.dev, pci->attr->pcidev.func);
        return gpu_uuid(hostname, busid, uuid);
    }

    switch (osdev->attr->osdev.type) {
        case HWLOC_OBJ_OSDEV_NETWORK:
            for (i = 0; i < osdev->infos_count; i++) {
                if (0 == strcasecmp(osdev->infos[i].name, "Address")) {
                    addr = osdev->infos[i].value;
                    break;
                }
            }
            /* could be IPv4 or IPv6 */
            cnt = (NULL == addr) ? 0 : countcolons(addr);
            if (5 == cnt) {
                pmix_asprintf(uuid, "ipv4://%s", addr);
            } else if (19 == cnt) {
                pmix_asprintf(uuid, "ipv6://%s", addr);
            } else {
                /* An interface with no hardware address, or one of a
                 * length we do not recognize, is still a device.  Refusing
                 * to name it removed it from every enumeration - and with
                 * it the whole PCI function, if this was the OS device
                 * chosen to name that function.  Fall back to the same
                 * node-qualified form GPUs and block devices use. */
                pmix_asprintf(uuid, "net://%s::%s", hostname, osdev->name);
            }
            break;

        case HWLOC_OBJ_OSDEV_OPENFABRICS:
            for (i = 0; i < osdev->infos_count; i++) {
                if (0 == strcasecmp(osdev->infos[i].name, "NodeGUID")) {
                    ngid = osdev->infos[i].value;
                } else if (0 == strcasecmp(osdev->infos[i].name, "SysImageGUID")) {
                    sgid = osdev->infos[i].value;
                }
            }
            /* The GUIDs are what make this uuid meaningful across the
             * fabric, so use them when the device has them.  Not every
             * device does, in two different ways:
             *
             *  - hwloc records each GUID only if the driver exposes it in
             *    sysfs.  A device missing either one used to be refused a
             *    uuid, which dropped it - and, if it named its PCI
             *    function, that whole function - from every enumeration.
             *    Name it by node and OS name instead.
             *
             *  - a driver can expose them as all zeros, as EFA does.  Used
             *    as-is that gives every such device on the node the SAME
             *    uuid, so naming one by uuid finds all of them.  Here the
             *    GUID form is kept and made unique by appending the node
             *    and OS name, rather than replaced: consumers in the field
             *    match a fabric device by parsing the two GUID fields out
             *    of "fab://<node>::<sysimage>" and comparing them to what
             *    hwloc reports, and a zero-GUID device they can match today
             *    must stay matchable. */
            if (NULL == ngid || NULL == sgid) {
                pmix_asprintf(uuid, "fab://%s::%s", hostname, osdev->name);
            } else if (!guid_is_set(ngid)) {
                pmix_asprintf(uuid, "fab://%s::%s::%s::%s", ngid, sgid,
                              hostname, osdev->name);
            } else {
                pmix_asprintf(uuid, "fab://%s::%s", ngid, sgid);
            }
            break;

        case HWLOC_OBJ_OSDEV_GPU:
        case HWLOC_OBJ_OSDEV_COPROC:
            return gpu_uuid(hostname, osdev->name, uuid);

        case HWLOC_OBJ_OSDEV_BLOCK:
            pmix_asprintf(uuid, "blk://%s::%s", hostname, osdev->name);
            break;

        default:
            return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    if (NULL == *uuid) {
        return PMIX_ERR_NOMEM;
    }
    return PMIX_SUCCESS;
}

/* Does this OS device answer to the caller's name?  Any of these spellings
 * counts: the OS name hwloc gave it, the uuid PMIx reports for it, the
 * vendor identity recorded on it, or the bus id of the PCI function it
 * hangs off.  The last two are how the software that will USE a device
 * knows it - a GPU runtime reports a vendor uuid and a PCI bus id, never a
 * PMIx uuid - so accepting them is what lets such a caller name a device
 * without first translating it through an enumeration of its own.
 *
 * "osdev" is NULL for a GPU reported only as its PCI function, which then
 * answers to its bus id and its uuid. */
/* Does "devid" spell the bus id of this PCI function?  The fields are
 * compared by value rather than the string as text, because the tools a
 * caller copies a bus id from disagree on how wide to print the domain:
 * lspci -D and hwloc print four hex digits ("0000:06:00.0"), nvidia-smi
 * prints eight ("00000000:06:00.0"), and both name the same function.
 * The domain is required - without it a bus id is ambiguous on a machine
 * with more than one PCI domain - and each field must be plain hex digits
 * of at most its width, so nothing that merely parses as a number (a sign,
 * a "0x", a trailing suffix) is taken for one. */
static bool busid_named(hwloc_obj_t pci, const char *devid)
{
    static const char seps[4] = {':', ':', '.', '\0'};
    static const size_t maxlen[4] = {8, 2, 2, 1};
    unsigned long field[4];
    const char *p = devid;
    size_t n, len;

    for (n = 0; n < 4; n++) {
        for (len = 0; isxdigit((unsigned char) p[len]); len++) {
            ;
        }
        if (0 == len || maxlen[n] < len || seps[n] != p[len]) {
            return false;
        }
        field[n] = strtoul(p, NULL, 16);
        p += len + 1;
    }
    return (field[0] == pci->attr->pcidev.domain &&
            field[1] == pci->attr->pcidev.bus &&
            field[2] == pci->attr->pcidev.dev &&
            field[3] == pci->attr->pcidev.func);
}

static bool osdev_named(hwloc_obj_t osdev, hwloc_obj_t pci,
                        const char *hostname, const char *devid)
{
    char *uuid = NULL;
    const char *val;
    unsigned k;
    bool found;

    if (NULL == devid) {
        return false;
    }
    if (NULL != osdev) {
        if (NULL == osdev->name) {
            return false;
        }
        if (0 == strcasecmp(devid, osdev->name)) {
            return true;
        }
        /* a network interface's hardware address, as hwloc records it
         * and "ip link" prints it - the MAC of an Ethernet port, the
         * 20-byte address of an IP-over-InfiniBand one.  It is what the
         * ipv4:// and ipv6:// uuids carry after the scheme, so a caller
         * holding only the address need not know which scheme it would
         * be wrapped in.  No bus id can take this shape: a bus id's
         * third separator is a '.' */
        if (HWLOC_OBJ_OSDEV_NETWORK == osdev->attr->osdev.type) {
            val = hwloc_obj_get_info_by_name(osdev, "Address");
            if (NULL != val && 0 == strcasecmp(devid, val)) {
                return true;
            }
        }
        for (k = 0; NULL != vendor_id_keys[k].key; k++) {
            val = hwloc_obj_get_info_by_name(osdev, vendor_id_keys[k].key);
            if (NULL != val && 0 == strcasecmp(devid, val)) {
                return true;
            }
        }
    }
    if (NULL != pci) {
        if (busid_named(pci, devid)) {
            return true;
        }
        /* an identity read from the driver sits on the function */
        for (k = 0; NULL != vendor_id_keys[k].key; k++) {
            val = hwloc_obj_get_info_by_name(pci, vendor_id_keys[k].key);
            if (NULL != val && 0 == strcasecmp(devid, val)) {
                return true;
            }
        }
    }
    if (PMIX_SUCCESS != build_device_uuid(osdev, pci, hostname, &uuid)) {
        return false;
    }
    found = (0 == strcasecmp(devid, uuid));
    free(uuid);
    return found;
}

/* one candidate device while we are still collecting */
typedef struct {
    pmix_list_item_t super;
    hwloc_obj_t osdev;     /* the OS device that names the function, or NULL
                            * for a GPU hwloc reported as a function alone */
    hwloc_obj_t pci;       /* the function, or NULL */
    pmix_device_type_t type;
    /* the caller asked for this device by name or uuid.  Recorded per
     * candidate because the name they used may belong to an OS device other
     * than the one chosen to name the function - a fabric device and its
     * network device commonly share a function, and only one of the two can
     * be the name we report. */
    bool named;
} pmix_devcand_t;
static void cndcon(pmix_devcand_t *p)
{
    p->osdev = NULL;
    p->pci = NULL;
    p->type = PMIX_DEVTYPE_UNKNOWN;
    p->named = false;
}
static PMIX_CLASS_INSTANCE(pmix_devcand_t, pmix_list_item_t, cndcon, NULL);

/* Order by PCI bus id, with a device that has no PCI ancestor sorting last
 * by name.  The busid is rendered zero-padded and fixed-width, so comparing
 * the strings orders them exactly as comparing domain/bus/device/function
 * numerically would. */
static int devcmp(const void *a, const void *b)
{
    const pmix_hwloc_device_t *da = (const pmix_hwloc_device_t *) a;
    const pmix_hwloc_device_t *db = (const pmix_hwloc_device_t *) b;
    uint64_t ka, kb;

    /* NULL busid means no PCI ancestor: sort those last, by name */
    ka = (NULL == da->busid) ? UINT64_MAX : 0;
    kb = (NULL == db->busid) ? UINT64_MAX : 0;
    if (ka != kb) {
        return (ka < kb) ? -1 : 1;
    }
    if (NULL == da->busid) {
        return strcmp((NULL == da->dev.osname) ? "" : da->dev.osname,
                      (NULL == db->dev.osname) ? "" : db->dev.osname);
    }
    return strcmp(da->busid, db->busid);
}

pmix_status_t pmix_hwloc_get_devices(pmix_topology_t *topo,
                                     const char *hostname,
                                     pmix_device_type_t type,
                                     const char *devid,
                                     pmix_hwloc_device_t **devs,
                                     size_t *ndevs)
{
    hwloc_obj_t osdev, pci, tgt;
    pmix_list_t cands;
    pmix_devcand_t *c, *cnext, *match;
    pmix_hwloc_device_t *array = NULL;
    pmix_device_type_t dtype, matchtype;
    pmix_status_t rc = PMIX_SUCCESS;
    size_t n, ncands, ntypes;
    char *uuid = NULL;

    /* the hostname is not optional: a uuid that names the wrong node is
     * worse than no uuid, and defaulting it to the local one is exactly how
     * that happens */
    if (NULL == topo || NULL == topo->topology || NULL == hostname
        || NULL == devs || NULL == ndevs) {
        return PMIX_ERR_BAD_PARAM;
    }
    *devs = NULL;
    *ndevs = 0;

    /* an unspecified type means every type we know */
    if (PMIX_DEVTYPE_UNKNOWN == type) {
        ntypes = sizeof(table) / sizeof(pmix_type_conversion_t);
        for (n = 0; n < ntypes; n++) {
            type |= table[n].pxtype;
        }
    }

    PMIX_CONSTRUCT(&cands, pmix_list_t);

    /* Collect one candidate per PCI function.  Walking OS devices and
     * grouping them is what makes a GPU exposing a card node, a render node
     * and a vendor node come out as one device instead of three. */
    osdev = hwloc_get_next_osdev(topo->topology, NULL);
    while (NULL != osdev) {
        /* The name is not optional here: it is what we report as osname and
         * what a GPU's or block device's uuid is built from, and both of
         * those are strdup'd/printed straight from it. hwloc's XML importer
         * accepts an OS device with no name at all, and a topology reaches
         * this layer from wherever the XML came from - the local server's
         * export, another node's, an unpacked PMIX_TOPO off the wire - so
         * this is caller-supplied data, not something discovery guarantees.
         * A device we cannot name is not one we can report; skip it and let
         * any named sibling on the same PCI function still name it. */
        if (NULL == osdev->name) {
            goto next;
        }
        dtype = PMIX_DEVTYPE_UNKNOWN;
        ntypes = sizeof(table) / sizeof(pmix_type_conversion_t);
        for (n = 0; n < ntypes; n++) {
            if (osdev->attr->osdev.type == table[n].hwtype) {
                dtype = table[n].pxtype;
                break;
            }
        }
        /* A GPU is a GPU whether hwloc labelled its compute node GPU or
         * COPROC: "cuda0" is a coprocessor OS device and "renderD128" a gpu
         * one, and they are commonly two views of the same card.  Since the
         * function is named by whichever of them is most useful, a caller
         * asking for GPU alone would otherwise lose every GPU on a machine
         * whose vendor backend is loaded. */
        matchtype = dtype;
        if (PMIX_DEVTYPE_GPU == dtype || PMIX_DEVTYPE_COPROC == dtype) {
            matchtype = PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_COPROC;
        }
        if (PMIX_DEVTYPE_UNKNOWN == dtype || !(type & matchtype)) {
            goto next;
        }
        pci = pci_ancestor(osdev);
        /* a display-class device has to earn its place */
        if ((PMIX_DEVTYPE_GPU == dtype || PMIX_DEVTYPE_COPROC == dtype)
            && !is_compute_gpu(osdev, pci)) {
            goto next;
        }
        /* have we already got this function? */
        match = NULL;
        if (NULL != pci) {
            PMIX_LIST_FOREACH (c, &cands, pmix_devcand_t) {
                if (c->pci == pci) {
                    match = c;
                    break;
                }
            }
        }
        if (NULL != match) {
            /* the name the caller used wins the right to name the function -
             * asking for mlx5_0 and being told about ib0 is not an answer */
            if (osdev_named(osdev, pci, hostname, devid)) {
                match->osdev = osdev;
                match->type = dtype;
                match->named = true;
            } else if (!match->named && osdev_preferred(osdev, match->osdev)) {
                match->osdev = osdev;
                match->type = dtype;
            }
            goto next;
        }
        c = PMIX_NEW(pmix_devcand_t);
        if (NULL == c) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        c->osdev = osdev;
        c->pci = pci;
        c->type = dtype;
        c->named = osdev_named(osdev, pci, hostname, devid);
        pmix_list_append(&cands, &c->super);

    next:
        osdev = hwloc_get_next_osdev(topo->topology, osdev);
    }

    /* A 3D controller is a GPU even when hwloc found no OS device on it.
     *
     * PCI class 0x0302 is a GPU with no display function - a compute card,
     * which is what an NVIDIA data-center GPU reports.  The rules above
     * find a GPU through its OS devices, and an hwloc gathered without the
     * NVIDIA backend, on a node whose driver makes no DRM render node,
     * reports such a card as a PCI function and nothing else.  Left out
     * here, that node had "no GPU", and a request to place processes against
     * its GPUs was refused for the wrong reason - or a caller counting them
     * was told zero.  Reported, the device carries no vendor identity, so a
     * caller that has to name it to a GPU runtime can see exactly that and
     * say so.
     *
     * The display decoy is not affected: a VGA function (0x0300) - a BMC's
     * display adapter - still has to earn its place through a render node
     * or a vendor backend, and one with no OS device is not a GPU.  A 3D
     * controller cannot be that decoy, having no display function at all.
     *
     * With no OS device to name it, it is named by its PCI bus id, which is
     * also how GPU runtimes identify a device when asked by bus
     * (cudaDeviceGetByPCIBusId, hipDeviceGetByPCIBusId).  A function some
     * OS device already claimed above keeps that answer. */
    if (0 != (type & (PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_COPROC))) {
        pci = hwloc_get_next_pcidev(topo->topology, NULL);
        while (NULL != pci) {
            if (0x0302 == pci->attr->pcidev.class_id) {
                match = NULL;
                PMIX_LIST_FOREACH (c, &cands, pmix_devcand_t) {
                    if (c->pci == pci) {
                        match = c;
                        break;
                    }
                }
                if (NULL == match) {
                    c = PMIX_NEW(pmix_devcand_t);
                    if (NULL == c) {
                        rc = PMIX_ERR_NOMEM;
                        goto cleanup;
                    }
                    c->osdev = NULL;
                    c->pci = pci;
                    c->type = PMIX_DEVTYPE_GPU;
                    c->named = osdev_named(NULL, pci, hostname, devid);
                    pmix_list_append(&cands, &c->super);
                }
            }
            pci = hwloc_get_next_pcidev(topo->topology, pci);
        }
    }

    /* drop the ones we cannot name, or that the caller did not ask for by
     * name, then build the result */
    PMIX_LIST_FOREACH_SAFE (c, cnext, &cands, pmix_devcand_t) {
        rc = build_device_uuid(c->osdev, c->pci, hostname, &uuid);
        if (PMIX_SUCCESS != rc) {
            /* a device we cannot name is not one we can report */
            pmix_list_remove_item(&cands, &c->super);
            PMIX_RELEASE(c);
            continue;
        }
        if (NULL != devid && !c->named) {
            free(uuid);
            pmix_list_remove_item(&cands, &c->super);
            PMIX_RELEASE(c);
            continue;
        }
        free(uuid);
        uuid = NULL;
    }
    rc = PMIX_SUCCESS;

    ncands = pmix_list_get_size(&cands);
    if (0 == ncands) {
        /* not an error - the caller decides what an empty result means */
        goto cleanup;
    }

    array = (pmix_hwloc_device_t *) pmix_calloc(ncands, sizeof(pmix_hwloc_device_t));
    if (NULL == array) {
        rc = PMIX_ERR_NOMEM;
        goto cleanup;
    }

    n = 0;
    PMIX_LIST_FOREACH (c, &cands, pmix_devcand_t) {
        PMIx_Device_construct(&array[n].dev);
        rc = build_device_uuid(c->osdev, c->pci, hostname, &array[n].dev.uuid);
        if (PMIX_SUCCESS != rc) {
            goto cleanup;
        }
        array[n].dev.type = c->type;
        if (NULL != c->pci) {
            pmix_asprintf(&array[n].busid, "%04x:%02x:%02x.%01x",
                          c->pci->attr->pcidev.domain, c->pci->attr->pcidev.bus,
                          c->pci->attr->pcidev.dev, c->pci->attr->pcidev.func);
            array[n].pci_vendor = c->pci->attr->pcidev.vendor_id;
            array[n].pci_class = c->pci->attr->pcidev.class_id;
        }
        if (NULL != c->osdev) {
            array[n].dev.osname = strdup(c->osdev->name);
            vendor_id_of(c->osdev, c->pci, &array[n].vendor_id, &array[n].vendor);
            array[n].selector = device_selector(topo->topology, c->osdev, c->pci,
                                                array[n].vendor, array[n].vendor_id);
        } else if (NULL != array[n].busid) {
            /* a GPU reported as a function alone: named by its bus id.  No
             * vendor backend recorded anything on it - there is no OS device
             * for one to have written to - but an identity read from the
             * driver sits on the function itself, and is as good a name */
            array[n].dev.osname = strdup(array[n].busid);
            vendor_id_of(NULL, c->pci, &array[n].vendor_id, &array[n].vendor);
            array[n].selector = device_selector(topo->topology, NULL, c->pci,
                                                array[n].vendor, array[n].vendor_id);
        }
        if (NULL == array[n].dev.osname || (NULL != c->pci && NULL == array[n].busid)) {
            rc = PMIX_ERR_NOMEM;
            goto cleanup;
        }
        /* the device's locality is the nearest ancestor that has a cpuset */
        tgt = (NULL == c->osdev) ? c->pci : c->osdev;
        while (NULL != tgt && NULL == tgt->cpuset) {
            tgt = tgt->parent;
        }
        array[n].locality = tgt;
        array[n].obj = (NULL == c->pci) ? c->osdev : c->pci;
        ++n;
    }

    qsort(array, ncands, sizeof(pmix_hwloc_device_t), devcmp);

    *devs = array;
    *ndevs = ncands;
    array = NULL;

cleanup:
    if (NULL != array) {
        pmix_hwloc_release_devices(array, ncands);
    }
    PMIX_LIST_DESTRUCT(&cands);
    return rc;
}

void pmix_hwloc_release_devices(pmix_hwloc_device_t *devs, size_t ndevs)
{
    size_t n;

    if (NULL == devs) {
        return;
    }
    for (n = 0; n < ndevs; n++) {
        PMIx_Device_destruct(&devs[n].dev);
        if (NULL != devs[n].busid) {
            free(devs[n].busid);
        }
        if (NULL != devs[n].vendor_id) {
            free(devs[n].vendor_id);
        }
        if (NULL != devs[n].vendor) {
            free(devs[n].vendor);
        }
        if (NULL != devs[n].selector) {
            free(devs[n].selector);
        }
        /* locality is borrowed from the topology */
    }
    free(devs);
}

pmix_status_t pmix_hwloc_levelzero_hierarchy(pmix_topology_t *topo, char **mode)
{
    hwloc_obj_t osdev, pci, child;
    unsigned nroots;

    if (NULL == topo || NULL == topo->topology || NULL == mode) {
        return PMIX_ERR_BAD_PARAM;
    }
    *mode = NULL;

    osdev = hwloc_get_next_osdev(topo->topology, NULL);
    while (NULL != osdev) {
        if (NULL == levelzero_ordinal(osdev)) {
            goto next;
        }
        /* a root device that reports tiles of its own is the composite
         * model: zeDeviceGet handed back the card, not its tiles */
        if (levelzero_has_tiles(osdev)) {
            *mode = strdup("COMPOSITE");
            return (NULL == *mode) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
        }
        /* and two root devices on one PCI function is the flat model: the
         * only way one card yields two devices is if its tiles were the
         * devices */
        pci = pci_ancestor(osdev);
        if (NULL != pci) {
            nroots = 0;
            for (child = pci->io_first_child; NULL != child; child = child->next_sibling) {
                if (NULL != levelzero_ordinal(child)) {
                    ++nroots;
                }
            }
            if (1 < nroots) {
                *mode = strdup("FLAT");
                return (NULL == *mode) ? PMIX_ERR_NOMEM : PMIX_SUCCESS;
            }
        }

    next:
        osdev = hwloc_get_next_osdev(topo->topology, osdev);
    }

    /* Either there are no Level Zero devices here, or every card is a
     * single tile - in which case the models do not differ and there is
     * nothing to state */
    return PMIX_ERR_TAKE_NEXT_OPTION;
}

/* Is there a PCI device from this vendor whose class matches under the
 * given mask?  The mask is what separates the two public entries below:
 * 0xffff asks about one exact class/subclass pair, 0xff00 about a whole
 * base class. */
static pmix_status_t check_vendor(pmix_topology_t *topo,
                                  unsigned short vendorID,
                                  uint16_t class, uint16_t mask)
{
    hwloc_obj_t device;

    if (NULL == topo || NULL == topo->topology) {
        return PMIX_ERR_BAD_PARAM;
    }
    if (!pmix_hwloc_source_ok(topo->source)) {
        return PMIX_ERR_TAKE_NEXT_OPTION;
    }

    device = hwloc_get_next_pcidev(topo->topology, NULL);
    while (NULL != device) {
        if ((class & mask) == (device->attr->pcidev.class_id & mask) &&
            device->attr->pcidev.vendor_id == vendorID) {
            return PMIX_SUCCESS;
        }
        device = hwloc_get_next_pcidev(topo->topology, device);
    }
    return PMIX_ERR_NOT_AVAILABLE;
}

pmix_status_t pmix_hwloc_check_vendor(pmix_topology_t *topo,
                                      unsigned short vendorID,
                                      uint16_t class)
{
    return check_vendor(topo, vendorID, class, 0xffff);
}

pmix_status_t pmix_hwloc_check_vendor_baseclass(pmix_topology_t *topo,
                                                unsigned short vendorID,
                                                uint8_t baseclass)
{
    return check_vendor(topo, vendorID, (uint16_t) baseclass << 8, 0xff00);
}


static int set_flags(hwloc_topology_t topo, unsigned int flags)
{
    int ret = hwloc_topology_set_io_types_filter(topo, HWLOC_TYPE_FILTER_KEEP_IMPORTANT);
    if (0 != ret) {
        return ret;
    }
    if (0 != hwloc_topology_set_flags(topo, flags)) {
        return PMIX_ERR_INIT;
    }
    // Blacklist the "gl" component due to potential conflicts.
    // See "https://github.com/open-mpi/ompi/issues/10025" for
    // an explanation. Sadly, HWLOC doesn't define version numbers
    // until v2.0, so we cannot check versions here. Fortunately,
    // the blacklist ability was added in HWLOC v2.1, so we can't
    // do it for earlier versions anyway.
    hwloc_topology_set_components(topo, HWLOC_TOPOLOGY_COMPONENTS_FLAG_BLACKLIST, "gl");

    return PMIX_SUCCESS;
}

static char *popstr(pmix_cb_t *cb)
{
    pmix_list_t *kvs = &cb->kvs;
    pmix_kval_t *kv;
    char *str;

    if (1 != pmix_list_get_size(kvs)) {
        return NULL;
    }
    kv = (pmix_kval_t *) pmix_list_get_first(kvs);
    if (PMIX_STRING != kv->value->type) {
        return NULL;
    }
    str = kv->value->data.string;
    kv->value->data.string = NULL;
    kv = (pmix_kval_t *) pmix_list_remove_first(kvs);
    while (NULL != kv) {
        PMIX_RELEASE(kv);
        kv = (pmix_kval_t *) pmix_list_remove_first(kvs);
    }
    return str;
}

static size_t popsize(pmix_cb_t *cb)
{
    pmix_list_t *kvs = &cb->kvs;
    pmix_kval_t *kv;
    size_t sz;

    /* SIZE_MAX, not UINT64_MAX: the return type is size_t, so the wider
     * spelling is not the sentinel the caller can test for on a build where
     * the two differ */
    if (1 != pmix_list_get_size(kvs)) {
        return SIZE_MAX;
    }
    kv = (pmix_kval_t *) pmix_list_get_first(kvs);
    if (PMIX_SIZE != kv->value->type) {
        return SIZE_MAX;
    }
    sz = kv->value->data.size;
    kv = (pmix_kval_t *) pmix_list_remove_first(kvs);
    while (NULL != kv) {
        PMIX_RELEASE(kv);
        kv = (pmix_kval_t *) pmix_list_remove_first(kvs);
    }
    return sz;
}

static pmix_topology_t *popptr(pmix_cb_t *cb)
{
    pmix_list_t *kvs = &cb->kvs;
    pmix_kval_t *kv;
    pmix_topology_t *t;

    if (1 != pmix_list_get_size(kvs)) {
        return NULL;
    }
    kv = (pmix_kval_t *) pmix_list_get_first(kvs);
    if (PMIX_TOPO != kv->value->type) {
        return NULL;
    }
    t = kv->value->data.topo;
    kv->value->data.topo = NULL;
    kv = (pmix_kval_t *) pmix_list_remove_first(kvs);
    while (NULL != kv) {
        PMIX_RELEASE(kv);
        kv = (pmix_kval_t *) pmix_list_remove_first(kvs);
    }
    return t;
}

static pmix_status_t load_xml(char *xml)
{
    size_t len = strlen(xml) + 1;

    if (!pmix_hwloc_xml_ok(xml, len)) {
        pmix_output_verbose(2, pmix_hwloc_output,
                            "%s:%s XML refused", __FILE__, __func__);
        return PMIX_ERR_BAD_PARAM;
    }
    /* load the topology */
    if (0 != hwloc_topology_init((hwloc_topology_t *) &pmix_globals.topology.topology)) {
        return PMIX_ERROR;
    }
    if (0 != hwloc_topology_set_xmlbuffer(pmix_globals.topology.topology, xml, (int) len)) {
        goto discard;
    }
    /* since we are loading this from an external source, we have to
     * explicitly set a flag so hwloc sets things up correctly
     */
    if (0 != set_flags(pmix_globals.topology.topology, HWLOC_TOPOLOGY_FLAG_IS_THISSYSTEM)) {
        goto discard;
    }
    /* now load the topology */
    if (0 != hwloc_topology_load(pmix_globals.topology.topology)) {
        goto discard;
    }
    pmix_globals.topology.source = strdup("hwloc"); // don't know the version?
    return PMIX_SUCCESS;

discard:
    /* clear the cache along with the object, for the reason spelled out at
     * setup_topology()'s own discard label. The caller falls through to the
     * next acquisition method, which normally overwrites this pointer on its
     * way in - but only if ITS hwloc_topology_init succeeds, and a failure
     * there returns with whatever was left here. */
    hwloc_topology_destroy(pmix_globals.topology.topology);
    pmix_globals.topology.topology = NULL;
    return PMIX_ERROR;
}

static void print_maps(void)
{

    FILE *maps_file = fopen("/proc/self/maps", "r");
    if (NULL != maps_file) {
        char line[256];
        pmix_output(0, "%s Dumping /proc/self/maps", PMIX_NAME_PRINT(&pmix_globals.myid));
        while (NULL != fgets(line, sizeof(line), maps_file)) {
            char *end = strchr(line, '\n');
            if (NULL != end) {
                *end = '\0';
            }
            pmix_output(0, "%s", line);
        }
        fclose(maps_file);
    }
}

static int get_locality_string_by_depth(int d, hwloc_cpuset_t cpuset, hwloc_cpuset_t result)
{
    hwloc_obj_t obj;
    unsigned width, w;

    /* get the width of the topology at this depth */
    width = hwloc_get_nbobjs_by_depth(pmix_globals.topology.topology, d);
    if (0 == width) {
        return -1;
    }

    /* scan all objects at this depth to see if
     * the location overlaps with them
     */
    for (w = 0; w < width; w++) {
        /* get the object at this depth/index */
        obj = hwloc_get_obj_by_depth(pmix_globals.topology.topology, d, w);
        /* see if the location intersects with it */
        if (hwloc_bitmap_intersects(obj->cpuset, cpuset)) {
            hwloc_bitmap_set(result, w);
        }
    }

    return 0;
}

static int enough_space(const char *dir, size_t space_req, uint64_t *space_avail, bool *result)
{
    uint64_t avail = 0;
    size_t fluff = (size_t)(.05 * space_req);
    int rc;

    *result = false;
    if (PMIX_SUCCESS == (rc = pmix_path_df(dir, &avail))) {
        *result = (avail >= space_req + fluff);
    }
    *space_avail = avail;
    return rc;
}
