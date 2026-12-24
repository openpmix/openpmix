/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the GDS datastore: the framework's module-selection
 * entry points, the base modex envelope walker, and the assigned
 * module's cache/store/fetch behavior.
 *
 * The component-internal symbols (pmix_gds_hash_*) are not exported from
 * libpmix, so everything here drives the *assigned module* the way the
 * rest of the library does: through the PMIX_GDS_* macros in gds.h,
 * which call through the module's function-pointer table, and through
 * PMIx_server_register_nspace(), which reaches cache_job_info.
 *
 * Each case names the specific behavior it pins down. Several of them
 * cover inputs that arrive from a host or a peer and were previously
 * taken on trust:
 *
 *   - a PMIX_GDS_MODULE directive whose value is not a usable string
 *     (module selection split it and walked the result unconditionally),
 *   - a node or proc map presented as PMIX_STRING or PMIX_REGEX2 rather
 *     than PMIX_REGEX, inside a PMIX_JOB_INFO_ARRAY (only the byte-object
 *     form was decoded there),
 *   - a PMIX_NODE_INFO_ARRAY that identifies its node by nodeid alone,
 *     followed by a hostname-qualified lookup (the stored NULL hostname
 *     reached strcmp),
 *   - a PMIX_QUALIFIED_VALUE carrying an empty data array (the primary
 *     value was read out of bounds and SIZE_MAX qualifiers requested).
 *
 * A different class of case covers what the datastore *computes* rather
 * than what it is given: the per-proc hostname, nodeid, local rank and
 * node rank derived from the node and proc maps are assumptions, so the
 * host's own PMIX_PROC_INFO_ARRAY has to win - but per rank and per key.
 * That decision used to be made once for the whole job, which lost those
 * keys for every proc a host did not fully describe.
 *
 * The base modex walker case pins the contract every component's
 * store_modex callback has to honor: it is called once per proc blob and
 * then once per involved nspace with a NULL buffer, and a callback that
 * reports anything but PMIX_SUCCESS for a blob it consumed successfully
 * silently truncates the rest of that server's contribution.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#include "src/class/pmix_list.h"
#include "src/mca/base/pmix_mca_base_var.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"
#include "src/util/pmix_output.h"

#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "src/util/pmix_hash.h"

#include "cost.h"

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

static pmix_server_module_t mymodule = {0};

/* PMIx_server_register_nspace() reports a request it was able to satisfy
 * without deferring as PMIX_OPERATION_SUCCEEDED rather than
 * PMIX_SUCCESS. Both mean the job was registered. */
static bool registered(pmix_status_t rc)
{
    return (PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
}

/* ------------------------------------------------------------------ */
/* module selection                                                     */
/* ------------------------------------------------------------------ */

/* pmix_gds_base_assign_module() hands each module's assign_module the
 * caller's directives. A PMIX_GDS_MODULE directive reaches us from the
 * application or from the environment, so its value is not guaranteed to
 * be the string the attribute calls for. Every one of these must still
 * resolve to a module rather than dereferencing a NULL split result. */
static void test_assign_module(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t info;
    uint32_t bogus = 42;

    fprintf(stdout, "\n-- module selection --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    report("no directives resolves to a module", NULL != mod);

    /* the well-formed request, so the malformed cases below are being
     * compared against something known to work */
    PMIX_INFO_LOAD(&info, PMIX_GDS_MODULE, "hash", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&info, 1);
    report("PMIX_GDS_MODULE=\"hash\" selects hash",
           NULL != mod && 0 == strcmp(mod->name, "hash"));
    PMIX_INFO_DESTRUCT(&info);

    /* a string value that splits to nothing: PMIx_Argv_split("") returns
     * NULL, which was then indexed */
    PMIX_INFO_LOAD(&info, PMIX_GDS_MODULE, "", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&info, 1);
    report("PMIX_GDS_MODULE=\"\" resolves to a module", NULL != mod);
    PMIX_INFO_DESTRUCT(&info);

    /* a string of nothing but delimiters splits to nothing as well */
    PMIX_INFO_LOAD(&info, PMIX_GDS_MODULE, ",,,", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&info, 1);
    report("PMIX_GDS_MODULE=\",,,\" resolves to a module", NULL != mod);
    PMIX_INFO_DESTRUCT(&info);

    /* declared PMIX_STRING but carrying no string */
    PMIX_INFO_LOAD(&info, PMIX_GDS_MODULE, NULL, PMIX_STRING);
    mod = pmix_gds_base_assign_module(&info, 1);
    report("PMIX_GDS_MODULE with a NULL string resolves to a module",
           NULL != mod);
    PMIX_INFO_DESTRUCT(&info);

    /* the wrong type entirely - data.string would be a small integer */
    PMIX_INFO_LOAD(&info, PMIX_GDS_MODULE, &bogus, PMIX_UINT32);
    mod = pmix_gds_base_assign_module(&info, 1);
    report("PMIX_GDS_MODULE of the wrong type resolves to a module",
           NULL != mod);
    PMIX_INFO_DESTRUCT(&info);

    /* a name no component answers to still has to produce a module -
     * every module offers itself, a match only raises its bid */
    PMIX_INFO_LOAD(&info, PMIX_GDS_MODULE, "no-such-gds-module", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&info, 1);
    report("an unknown PMIX_GDS_MODULE name resolves to a module",
           NULL != mod);
    PMIX_INFO_DESTRUCT(&info);
}

/* ------------------------------------------------------------------ */
/* the base modex envelope walker                                       */
/* ------------------------------------------------------------------ */

static size_t modex_nblobs = 0;   /* callbacks carrying a buffer */
static size_t modex_ndone = 0;    /* callbacks carrying NULL     */
static pmix_rank_t modex_ranks[8];
static char modex_nspaces[8][PMIX_MAX_NSLEN + 1];
static pmix_status_t modex_cb_rc = PMIX_SUCCESS;
static pmix_collect_t modex_last_kind = PMIX_COLLECT_INVALID;

/* the PMIX_GDS_MODEX_* flags every rank blob built here carries - none,
 * unless a case sets them for the blobs it builds */
static uint8_t no_blob_flags = 0;

static uint8_t modex_last_flags = 0;

static pmix_status_t modex_cb(pmix_proc_t *proc, pmix_buffer_t *pbkt, uint8_t kind,
                              uint8_t flags)
{
    modex_last_kind = (pmix_collect_t) kind;
    if (NULL != pbkt) {
        modex_last_flags = flags;
    }
    if (NULL == pbkt) {
        ++modex_ndone;
        return PMIX_SUCCESS;
    }
    if (modex_nblobs < sizeof(modex_ranks) / sizeof(modex_ranks[0])) {
        modex_ranks[modex_nblobs] = proc->rank;
        pmix_strncpy(modex_nspaces[modex_nblobs], proc->nspace, PMIX_MAX_NSLEN);
    }
    ++modex_nblobs;
    return modex_cb_rc;
}

/* true if every blob the callback saw came from the named nspace */
static bool modex_all_from(const char *nspace)
{
    size_t n, lim = modex_nblobs;

    if (lim > sizeof(modex_ranks) / sizeof(modex_ranks[0])) {
        lim = sizeof(modex_ranks) / sizeof(modex_ranks[0]);
    }
    for (n = 0; n < lim; n++) {
        if (0 != strcmp(modex_nspaces[n], nspace)) {
            return false;
        }
    }
    return true;
}

/* Build the envelope pmix_gds_base_store_modex() expects: an outer byte
 * object per contributing server, holding a compression flag and a byte
 * object of rank-level data; that inner object holds a collect-flag byte
 * followed by one byte object per contributing proc. */
static pmix_status_t build_modex(pmix_buffer_t *out, const char *nspace,
                                 pmix_rank_t *ranks, size_t nranks,
                                 uint8_t collect)
{
    pmix_buffer_t ranklevel, serverlevel, pbkt;
    pmix_byte_object_t bo;
    pmix_status_t rc;
    pmix_proc_t proc;
    bool compressed = false;
    size_t n;

    PMIX_CONSTRUCT(&ranklevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &collect, 1, PMIX_BYTE);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }
    for (n = 0; n < nranks; n++) {
        PMIX_LOAD_PROCID(&proc, nspace, ranks[n]);
        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &proc, 1, PMIX_PROC);
        if (PMIX_SUCCESS == rc) {
            /* the blob's flags - none */
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &no_blob_flags, 1, PMIX_UINT8);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&pbkt);
            PMIX_DESTRUCT(&ranklevel);
            return rc;
        }
        PMIX_UNLOAD_BUFFER(&pbkt, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        PMIX_DESTRUCT(&pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&ranklevel);
            return rc;
        }
    }

    PMIX_CONSTRUCT(&serverlevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &compressed, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&serverlevel);
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }
    PMIX_UNLOAD_BUFFER(&ranklevel, bo.bytes, bo.size);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&ranklevel);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&serverlevel);
        return rc;
    }

    PMIX_UNLOAD_BUFFER(&serverlevel, bo.bytes, bo.size);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, out, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&serverlevel);
    return rc;
}

/* Same envelope as build_modex(), but each proc blob carries the given
 * key/value pairs after the proc - which is what a real contribution
 * looks like, and what a fetch needs in order to have anything to find.
 * The blob format after the proc is pmix_kval_t until end of buffer;
 * see server_store_modex_cb() in gds/shmem3. */
static pmix_status_t build_modex_kvs(pmix_buffer_t *out, const char *nspace,
                                     pmix_rank_t *ranks, size_t nranks,
                                     pmix_kval_t *kvs, size_t nkvs,
                                     uint8_t collect)
{
    pmix_buffer_t ranklevel, serverlevel, pbkt;
    pmix_byte_object_t bo;
    pmix_status_t rc;
    pmix_proc_t proc;
    bool compressed = false;
    size_t n, m;

    PMIX_CONSTRUCT(&ranklevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &collect, 1, PMIX_BYTE);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }
    for (n = 0; n < nranks; n++) {
        PMIX_LOAD_PROCID(&proc, nspace, ranks[n]);
        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &proc, 1, PMIX_PROC);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &no_blob_flags, 1, PMIX_UINT8);
        }
        for (m = 0; PMIX_SUCCESS == rc && m < nkvs; m++) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &kvs[m], 1, PMIX_KVAL);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&pbkt);
            PMIX_DESTRUCT(&ranklevel);
            return rc;
        }
        PMIX_UNLOAD_BUFFER(&pbkt, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        PMIX_DESTRUCT(&pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&ranklevel);
            return rc;
        }
    }

    PMIX_CONSTRUCT(&serverlevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &compressed, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&serverlevel);
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }
    PMIX_UNLOAD_BUFFER(&ranklevel, bo.bytes, bo.size);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&ranklevel);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&serverlevel);
        return rc;
    }

    PMIX_UNLOAD_BUFFER(&serverlevel, bo.bytes, bo.size);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, out, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&serverlevel);
    return rc;
}

/* build_modex_kvs() with one uint32 key/value pair per proc. */
static pmix_status_t build_modex_kv(pmix_buffer_t *out, const char *nspace,
                                    pmix_rank_t *ranks, size_t nranks,
                                    const char *key, uint32_t value,
                                    uint8_t collect)
{
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_status_t rc;

    PMIX_VALUE_LOAD(&val, &value, PMIX_UINT32);
    kv.key = (char *) key;
    kv.value = &val;
    rc = build_modex_kvs(out, nspace, ranks, nranks, &kv, 1, collect);
    PMIX_VALUE_DESTRUCT(&val);
    return rc;
}

/* Same envelope again, with a caller-chosen number of key/value pairs
 * per proc: ranks[n] carries nkeys[n] distinct keys, "gds.modex.k<i>"
 * holding i. */
static pmix_status_t build_modex_nkv(pmix_buffer_t *out, const char *nspace,
                                     pmix_rank_t *ranks, size_t *nkeys,
                                     size_t nranks)
{
    pmix_buffer_t ranklevel, serverlevel, pbkt;
    pmix_byte_object_t bo;
    pmix_status_t rc;
    pmix_proc_t proc;
    pmix_kval_t kv;
    pmix_value_t val;
    bool compressed = false;
    uint8_t collect = PMIX_COLLECT_YES;
    char key[PMIX_MAX_KEYLEN + 1];
    uint32_t value;
    size_t n, k;

    PMIX_CONSTRUCT(&ranklevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &collect, 1, PMIX_BYTE);
    for (n = 0; PMIX_SUCCESS == rc && n < nranks; n++) {
        PMIX_LOAD_PROCID(&proc, nspace, ranks[n]);
        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &proc, 1, PMIX_PROC);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &no_blob_flags, 1, PMIX_UINT8);
        }
        for (k = 0; PMIX_SUCCESS == rc && k < nkeys[n]; k++) {
            snprintf(key, sizeof(key), "gds.modex.k%zu", k);
            value = (uint32_t) k;
            PMIX_VALUE_LOAD(&val, &value, PMIX_UINT32);
            kv.key = key;
            kv.value = &val;
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &kv, 1, PMIX_KVAL);
            PMIX_VALUE_DESTRUCT(&val);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_UNLOAD_BUFFER(&pbkt, bo.bytes, bo.size);
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &bo, 1,
                             PMIX_BYTE_OBJECT);
            PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        }
        PMIX_DESTRUCT(&pbkt);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }

    PMIX_CONSTRUCT(&serverlevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &compressed, 1, PMIX_BOOL);
    if (PMIX_SUCCESS == rc) {
        PMIX_UNLOAD_BUFFER(&ranklevel, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &bo, 1,
                         PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&ranklevel);
    if (PMIX_SUCCESS == rc) {
        PMIX_UNLOAD_BUFFER(&serverlevel, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, out, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    }
    PMIX_DESTRUCT(&serverlevel);
    return rc;
}

/* Same envelope, but the rank-level block carries procs from more than
 * one nspace - which is what a fence spanning two local nspaces
 * produces, and what the nspace filter has to sort out. */
static pmix_status_t build_modex_mixed(pmix_buffer_t *out,
                                       pmix_proc_t *procs, size_t nprocs)
{
    pmix_buffer_t ranklevel, serverlevel, pbkt;
    pmix_byte_object_t bo;
    pmix_status_t rc;
    uint8_t collect = 1;
    bool compressed = false;
    size_t n;

    PMIX_CONSTRUCT(&ranklevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &collect, 1, PMIX_BYTE);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }
    for (n = 0; n < nprocs; n++) {
        PMIX_CONSTRUCT(&pbkt, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &procs[n], 1, PMIX_PROC);
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &no_blob_flags, 1, PMIX_UINT8);
        }
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&pbkt);
            PMIX_DESTRUCT(&ranklevel);
            return rc;
        }
        PMIX_UNLOAD_BUFFER(&pbkt, bo.bytes, bo.size);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &ranklevel, &bo, 1, PMIX_BYTE_OBJECT);
        PMIX_BYTE_OBJECT_DESTRUCT(&bo);
        PMIX_DESTRUCT(&pbkt);
        if (PMIX_SUCCESS != rc) {
            PMIX_DESTRUCT(&ranklevel);
            return rc;
        }
    }

    PMIX_CONSTRUCT(&serverlevel, pmix_buffer_t);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &compressed, 1, PMIX_BOOL);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&serverlevel);
        PMIX_DESTRUCT(&ranklevel);
        return rc;
    }
    PMIX_UNLOAD_BUFFER(&ranklevel, bo.bytes, bo.size);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &serverlevel, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&ranklevel);
    if (PMIX_SUCCESS != rc) {
        PMIX_DESTRUCT(&serverlevel);
        return rc;
    }

    PMIX_UNLOAD_BUFFER(&serverlevel, bo.bytes, bo.size);
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, out, &bo, 1, PMIX_BYTE_OBJECT);
    PMIX_BYTE_OBJECT_DESTRUCT(&bo);
    PMIX_DESTRUCT(&serverlevel);
    return rc;
}

/* A fence can span local nspaces that were assigned different gds
 * modules, so the same payload is walked once per nspace, each pass
 * storing only that nspace's blobs. Passing NULL still stores
 * everything, which is what a single-module caller wants. */
static void test_store_modex_nspace_filter(void)
{
    pmix_buffer_t buf;
    pmix_server_trkr_t trk;
    pmix_proc_t procs[4];
    pmix_status_t rc;

    fprintf(stdout, "\n-- modex walker: per-nspace filtering --\n");

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;

    PMIX_LOAD_PROCID(&procs[0], "gds-modex-nsA", 0);
    PMIX_LOAD_PROCID(&procs[1], "gds-modex-nsB", 0);
    PMIX_LOAD_PROCID(&procs[2], "gds-modex-nsA", 1);
    PMIX_LOAD_PROCID(&procs[3], "gds-modex-nsB", 1);

    /* filtering to one nspace delivers only its blobs, and signals done
     * once - for that nspace alone */
    modex_nblobs = modex_ndone = 0;
    modex_cb_rc = PMIX_SUCCESS;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_mixed(&buf, procs, 4);
    report("mixed-nspace envelope builds", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, "gds-modex-nsA", modex_cb, &trk);
        report("filtered store_modex succeeds", PMIX_SUCCESS == rc);
        report("filtered store_modex delivers only that nspace's blobs",
               2 == modex_nblobs);
        report("filtered store_modex delivers no other nspace",
               modex_all_from("gds-modex-nsA"));
        report("filtered store_modex signals done once", 1 == modex_ndone);
    }
    PMIX_DESTRUCT(&buf);

    /* the other nspace's blobs are still reachable on its own pass -
     * i.e. filtering does not consume or skip past them permanently */
    modex_nblobs = modex_ndone = 0;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_mixed(&buf, procs, 4);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, "gds-modex-nsB", modex_cb, &trk);
        report("the second nspace's pass sees its own blobs",
               PMIX_SUCCESS == rc && 2 == modex_nblobs
                   && modex_all_from("gds-modex-nsB"));
    }
    PMIX_DESTRUCT(&buf);

    /* a NULL filter stores everything, and signals done once per nspace */
    modex_nblobs = modex_ndone = 0;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_mixed(&buf, procs, 4);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("an unfiltered walk delivers every blob",
               PMIX_SUCCESS == rc && 4 == modex_nblobs);
        report("an unfiltered walk signals done once per nspace",
               2 == modex_ndone);
    }
    PMIX_DESTRUCT(&buf);

    /* a filter naming an nspace not present delivers nothing at all */
    modex_nblobs = modex_ndone = 0;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_mixed(&buf, procs, 4);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, "gds-modex-absent", modex_cb, &trk);
        report("a filter matching no blob delivers none",
               PMIX_SUCCESS == rc && 0 == modex_nblobs && 0 == modex_ndone);
    }
    PMIX_DESTRUCT(&buf);
}

/* The per-server flag byte says whether that server collected. Until
 * August 2026 the walker only asked whether the servers agreed with each
 * other, so a value they all agreed on and none of us could act on went
 * straight through and its blobs were stored as though they were an
 * ordinary contribution - which is what this pins down: a peer sending
 * a byte no release ever defined is refused rather than half-believed.
 *
 * Note each case asserts the *status*, not the blob count: a walk that
 * stops has usually delivered some blobs already, and how many is not
 * the contract. */
/* The per-blob flag byte: PMIX_GDS_MODEX_COMPLETE is passed through, a
 * bit the walker does not know is refused - PMIX_GDS_MODEX_OWN included,
 * which only the walker may set - a complete blob must name a rank, and
 * OWN is set exactly for the ranks this server keeps a modex log for. */
static void walk_one(const char *nspace, pmix_rank_t rank, uint8_t flags,
                     pmix_status_t *rc)
{
    pmix_buffer_t buf;
    pmix_server_trkr_t trk;
    pmix_rank_t ranks[1];

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    ranks[0] = rank;
    modex_nblobs = modex_ndone = 0;
    modex_last_flags = 0xff;
    modex_cb_rc = PMIX_SUCCESS;
    no_blob_flags = flags;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    *rc = build_modex(&buf, nspace, ranks, 1, PMIX_COLLECT_YES);
    no_blob_flags = 0;
    if (PMIX_SUCCESS == *rc) {
        *rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
    }
    PMIX_DESTRUCT(&buf);
}

static void test_store_modex_blob_flags(void)
{
    pmix_namespace_t *nptr, *ns;
    pmix_rank_info_t *info;
    pmix_nspace_t nsname;
    pmix_status_t rc;

    fprintf(stdout, "\n-- modex walker: the per-blob flag byte --\n");

    walk_one("gds-modex-ns", 0, 0, &rc);
    report("a blob with no flags is handed on with none",
           PMIX_SUCCESS == rc && 1 == modex_nblobs && 0 == modex_last_flags);
    walk_one("gds-modex-ns", 0, PMIX_GDS_MODEX_COMPLETE, &rc);
    report("a complete blob is handed on as complete",
           PMIX_SUCCESS == rc && PMIX_GDS_MODEX_COMPLETE == modex_last_flags);
    walk_one("gds-modex-ns", 0, 0x02, &rc);
    report("a flag no release defines is refused",
           PMIX_ERR_BAD_PARAM == rc && 0 == modex_nblobs);
    walk_one("gds-modex-ns", 0, PMIX_GDS_MODEX_OWN, &rc);
    report("the walker's own-rank flag is refused off the wire",
           PMIX_ERR_BAD_PARAM == rc && 0 == modex_nblobs);
    walk_one("gds-modex-ns", PMIX_RANK_WILDCARD, PMIX_GDS_MODEX_COMPLETE, &rc);
    report("a complete blob for a wildcard rank is refused",
           PMIX_ERR_BAD_PARAM == rc && 0 == modex_nblobs);
    walk_one("gds-modex-ns", PMIX_RANK_UNDEF, PMIX_GDS_MODEX_COMPLETE, &rc);
    report("a complete blob for an undefined rank is refused",
           PMIX_ERR_BAD_PARAM == rc && 0 == modex_nblobs);

    /* a namespace with a rank that has committed to us */
    PMIX_LOAD_NSPACE(nsname, "gds-modex-own");
    {
        pmix_info_t jinfo;
        uint32_t jsize = 4;

        PMIX_INFO_LOAD(&jinfo, PMIX_JOB_SIZE, &jsize, PMIX_UINT32);
        rc = PMIx_server_register_nspace(nsname, 1, &jinfo, 1, NULL, NULL);
        PMIX_INFO_DESTRUCT(&jinfo);
    }
    if (!registered(rc)) {
        report("a namespace to own a rank of registers", false);
        fprintf(stdout, "        (register: %s)\n", PMIx_Error_string(rc));
        return;
    }
    nptr = NULL;
    PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(ns->nspace, "gds-modex-own")) {
            nptr = ns;
            break;
        }
    }
    if (NULL == nptr) {
        report("a namespace to own a rank of registers", false);
        return;
    }
    info = PMIX_NEW(pmix_rank_info_t);
    info->pname.nspace = strdup("gds-modex-own");
    info->pname.rank = 3;
    info->modex_next_id = 1;
    pmix_list_append(&nptr->ranks, &info->super);

    walk_one("gds-modex-own", 3, 0, &rc);
    report("a rank of ours with a modex log is flagged own",
           PMIX_SUCCESS == rc && PMIX_GDS_MODEX_OWN == modex_last_flags);
    walk_one("gds-modex-own", 3, PMIX_GDS_MODEX_COMPLETE, &rc);
    report("...complete as well, when it is",
           PMIX_SUCCESS == rc &&
               (PMIX_GDS_MODEX_OWN | PMIX_GDS_MODEX_COMPLETE) == modex_last_flags);
    walk_one("gds-modex-own", 2, 0, &rc);
    report("another rank of the same namespace is not",
           PMIX_SUCCESS == rc && 0 == modex_last_flags);
    info->modex_next_id = 0;
    walk_one("gds-modex-own", 3, 0, &rc);
    report("nor is a rank of ours that has committed nothing",
           PMIX_SUCCESS == rc && 0 == modex_last_flags);

    pmix_list_remove_item(&nptr->ranks, &info->super);
    PMIX_RELEASE(info);
    PMIx_server_deregister_nspace(nsname, NULL, NULL);
}

static void test_store_modex_blob_info(void)
{
    pmix_buffer_t buf;
    pmix_server_trkr_t trk;
    pmix_rank_t ranks[1] = {0};
    pmix_status_t rc;

    fprintf(stdout, "\n-- modex walker: the per-server flag byte --\n");

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;

    /* the ordinary value still works - so the screens below are being
     * compared against something known to pass through them */
    modex_nblobs = modex_ndone = 0;
    modex_cb_rc = PMIX_SUCCESS;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex(&buf, "gds-modex-ns", ranks, 1, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("PMIX_COLLECT_YES is still stored",
               PMIX_SUCCESS == rc && 1 == modex_nblobs);
        report("the callback is told it was cumulative",
               PMIX_COLLECT_YES == modex_last_kind);
    }
    PMIX_DESTRUCT(&buf);

    /* a non-collecting contribution is equally acceptable on its own -
     * what the walker refuses is servers that disagree with each other */
    modex_nblobs = modex_ndone = 0;
    modex_last_kind = PMIX_COLLECT_INVALID;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex(&buf, "gds-modex-ns", ranks, 1, PMIX_COLLECT_NO);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("PMIX_COLLECT_NO is accepted", PMIX_SUCCESS == rc);
        report("the callback is told it did not collect",
               PMIX_COLLECT_NO == modex_last_kind);
    }
    PMIX_DESTRUCT(&buf);

    /* a value no release ever defined */
    modex_nblobs = modex_ndone = 0;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex(&buf, "gds-modex-ns", ranks, 1, 99);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("an undefined flag byte is refused", PMIX_ERR_BAD_PARAM == rc);
    }
    PMIX_DESTRUCT(&buf);

    /* Two servers disagreeing. This is the arm that makes a mixed-version
     * job fail loudly rather than silently: it is already implemented, so
     * an *older* receiver rejects a delta from a newer peer with no
     * change to its own code. Appending two single-server envelopes to
     * one buffer is exactly what the host's all-gather produces. */
    modex_nblobs = modex_ndone = 0;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex(&buf, "gds-modex-ns", ranks, 1, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        rc = build_modex(&buf, "gds-modex-ns", ranks, 1, PMIX_COLLECT_NO);
    }
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("servers disagreeing about the flag byte is refused",
               PMIX_ERR_BAD_PARAM == rc);
    }
    PMIX_DESTRUCT(&buf);
}

static void test_store_modex(void)
{
    pmix_buffer_t buf;
    pmix_server_trkr_t trk;
    pmix_rank_t ranks[3] = {0, 1, 2};
    pmix_status_t rc;

    fprintf(stdout, "\n-- base modex envelope walker --\n");

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;

    /* a callback that reports success for each blob sees every proc */
    modex_nblobs = modex_ndone = 0;
    modex_cb_rc = PMIX_SUCCESS;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex(&buf, "gds-modex-ns", ranks, 3, PMIX_COLLECT_YES);
    report("modex envelope builds", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("store_modex walks the envelope successfully", PMIX_SUCCESS == rc);
        report("store_modex delivers every proc blob", 3 == modex_nblobs);
        report("store_modex delivers rank 0 first",
               modex_nblobs > 0 && 0 == modex_ranks[0]);
        report("store_modex delivers rank 2 last",
               modex_nblobs > 2 && 2 == modex_ranks[2]);
        report("store_modex signals done once for the one nspace",
               1 == modex_ndone);
    }
    PMIX_DESTRUCT(&buf);

    /* A callback that reports a non-success status for a blob it
     * consumed stops the walk at that blob. This is the failure a
     * component sees if its callback returns the unpack "end of buffer"
     * code instead of PMIX_SUCCESS: the remaining procs are dropped, and
     * the caller is told the whole operation succeeded. */
    modex_nblobs = modex_ndone = 0;
    modex_cb_rc = PMIX_ERR_UNPACK_READ_PAST_END_OF_BUFFER;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex(&buf, "gds-modex-ns", ranks, 3, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_gds_base_store_modex(&buf, NULL, modex_cb, &trk);
        report("a callback that does not report success truncates the walk",
               1 == modex_nblobs);
    }
    PMIX_DESTRUCT(&buf);
    modex_cb_rc = PMIX_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* job registration: node/proc map forms                                */
/* ------------------------------------------------------------------ */

/* Register an nspace whose node and proc maps are carried in the given
 * pmix_data_type_t, either at the top level of the info array or nested
 * inside a PMIX_JOB_INFO_ARRAY. Returns the registration status. */
static pmix_status_t register_with_maps(const char *nspace, int nprocs,
                                        pmix_data_type_t maptype, bool nested)
{
    char *noderegex = NULL, *ppnregex = NULL;
    char *nodestr = NULL, *ppnstr = NULL;
    char rankstr[64];
    pmix_info_t *info, *iptr;
    pmix_data_array_t *array = NULL;
    pmix_nspace_t ns;
    pmix_status_t rc;
    size_t ninfo;
    int m;

    /* the plain-string forms the regex generators consume */
    nodestr = strdup(pmix_globals.hostname);
    ppnstr = NULL;
    for (m = 0; m < nprocs; m++) {
        snprintf(rankstr, sizeof(rankstr), "%s%d", (0 == m) ? "" : ",", m);
        if (NULL == ppnstr) {
            ppnstr = strdup(rankstr);
        } else {
            char *t = NULL;
            if (0 > asprintf(&t, "%s%s", ppnstr, rankstr)) {
                free(ppnstr);
                free(nodestr);
                return PMIX_ERR_NOMEM;
            }
            free(ppnstr);
            ppnstr = t;
        }
    }

    PMIx_generate_regex(nodestr, &noderegex);
    PMIx_generate_ppn(ppnstr, &ppnregex);

    ninfo = 4;
    PMIX_INFO_CREATE(iptr, ninfo);
    if (PMIX_STRING == maptype) {
        PMIX_INFO_LOAD(&iptr[0], PMIX_NODE_MAP, nodestr, PMIX_STRING);
        PMIX_INFO_LOAD(&iptr[1], PMIX_PROC_MAP, ppnstr, PMIX_STRING);
    } else {
        /* PMIx_generate_regex hands back whichever encoded form the
         * active preg component produces; load it under the requested
         * type so the datastore has to decode that form */
        PMIX_INFO_LOAD(&iptr[0], PMIX_NODE_MAP, noderegex, maptype);
        PMIX_INFO_LOAD(&iptr[1], PMIX_PROC_MAP, ppnregex, maptype);
    }
    PMIX_INFO_LOAD(&iptr[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&iptr[3], PMIX_UNIV_SIZE, &nprocs, PMIX_UINT32);

    if (nested) {
        PMIX_INFO_CREATE(info, 1);
        PMIX_DATA_ARRAY_CREATE(array, ninfo, PMIX_INFO);
        memcpy(array->array, iptr, ninfo * sizeof(pmix_info_t));
        /* the elements moved wholesale into the array */
        free(iptr);
        PMIX_LOAD_KEY(info[0].key, PMIX_JOB_INFO_ARRAY);
        info[0].value.type = PMIX_DATA_ARRAY;
        info[0].value.data.darray = array;
        ninfo = 1;
    } else {
        info = iptr;
    }

    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, nprocs, info, ninfo, NULL, NULL);

    PMIX_INFO_FREE(info, ninfo);
    free(nodestr);
    free(ppnstr);
    free(noderegex);
    free(ppnregex);
    return rc;
}

/* Ask the assigned module for a key on behalf of the server itself. */
static pmix_status_t fetch_key(const char *nspace, pmix_rank_t rank,
                               const char *key, pmix_list_t *kvs)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    /* move the results out before the caddy is torn down */
    while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs))) {
        pmix_list_append(kvs, &kv->super);
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return rc;
}

static void test_map_forms(void)
{
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_status_t rc;
    struct {
        const char *nspace;
        pmix_data_type_t type;
        bool nested;
        const char *what;
    } cases[] = {
        {"gds-map-regex", PMIX_REGEX, false, "top-level PMIX_REGEX maps"},
        {"gds-map-string", PMIX_STRING, false, "top-level PMIX_STRING maps"},
        {"gds-map-regex-nested", PMIX_REGEX, true,
         "PMIX_REGEX maps inside a PMIX_JOB_INFO_ARRAY"},
        {"gds-map-string-nested", PMIX_STRING, true,
         "PMIX_STRING maps inside a PMIX_JOB_INFO_ARRAY"},
    };
    size_t i;
    char label[160];

    fprintf(stdout, "\n-- node/proc map forms --\n");

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc = register_with_maps(cases[i].nspace, 2, cases[i].type,
                                cases[i].nested);
        snprintf(label, sizeof(label), "%s are accepted", cases[i].what);
        report(label, registered(rc));
        if (!registered(rc)) {
            fprintf(stdout, "        (register_nspace: %s)\n",
                    PMIx_Error_string(rc));
            continue;
        }
        /* decoding the maps is what produces a per-rank hostname, so a
         * form that was not decoded shows up as a missing key here */
        PMIX_CONSTRUCT(&kvs, pmix_list_t);
        rc = fetch_key(cases[i].nspace, 1, PMIX_HOSTNAME, &kvs);
        kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
        snprintf(label, sizeof(label), "%s yield a per-rank hostname",
                 cases[i].what);
        report(label,
               PMIX_SUCCESS == rc && NULL != kv &&
                   NULL != kv->value && PMIX_STRING == kv->value->type &&
                   NULL != kv->value->data.string &&
                   0 == strcmp(kv->value->data.string, pmix_globals.hostname));
        PMIX_LIST_DESTRUCT(&kvs);
    }
}

/* A process map gives each node's ranks in node-map order, so a node the
 * job placed nothing on is an empty field. It used to be dropped by the
 * parse, which left the proc map one entry short of the node map and the
 * registration refused; read the other way, every later node would have
 * been handed the next node's ranks. The empty node must also get no
 * local leader - there is no rank on it to name. */
static pmix_status_t fetch_node_key(const char *nspace, const char *host, const char *key,
                                    pmix_list_t *kvs)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t info[3];
    pmix_kval_t *kv;
    pmix_status_t rc;
    size_t n;

    PMIX_INFO_LOAD(&info[0], PMIX_OPTIONAL, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_INFO, NULL, PMIX_BOOL);
    PMIX_INFO_LOAD(&info[2], PMIX_HOSTNAME, host, PMIX_STRING);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, PMIX_RANK_UNDEF);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = PMIX_INTERNAL;
    cb.info = info;
    cb.ninfo = 3;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    while (NULL != (kv = (pmix_kval_t *) pmix_list_remove_first(&cb.kvs))) {
        pmix_list_append(kvs, &kv->super);
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    return rc;
}

static void test_map_empty_node(void)
{
    const char *ns = "gds-map-empty-node";
    char *noderegex = NULL, *ppnregex = NULL;
    pmix_info_t info[3];
    pmix_nspace_t nsp;
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_status_t rc;
    uint32_t nprocs = 4;
    size_t n;

    fprintf(stdout, "\n-- a node in the map with no procs --\n");

    PMIx_generate_regex("gdsut-a,gdsut-b,gdsut-c", &noderegex);
    PMIx_generate_ppn("0,1;;2,3", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(nsp, ns);
    rc = PMIx_server_register_nspace(nsp, 0, info, 3, NULL, NULL);
    for (n = 0; n < 3; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    free(noderegex);
    free(ppnregex);
    report("a map naming an empty node is accepted", registered(rc));
    if (!registered(rc)) {
        fprintf(stdout, "        (register_nspace: %s)\n", PMIx_Error_string(rc));
        return;
    }

    /* the ranks after the empty node stay on the node they were given */
    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_key(ns, 2, PMIX_HOSTNAME, &kvs);
    kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
    report("a rank after the empty node keeps its own node",
           PMIX_SUCCESS == rc && NULL != kv && NULL != kv->value &&
               PMIX_STRING == kv->value->type && NULL != kv->value->data.string &&
               0 == strcmp(kv->value->data.string, "gdsut-c"));
    PMIX_LIST_DESTRUCT(&kvs);

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_node_key(ns, "gdsut-b", PMIX_LOCAL_PEERS, &kvs);
    kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
    report("the empty node's local peers are an empty list",
           PMIX_SUCCESS == rc && NULL != kv && NULL != kv->value &&
               PMIX_STRING == kv->value->type && NULL != kv->value->data.string &&
               '\0' == kv->value->data.string[0]);
    PMIX_LIST_DESTRUCT(&kvs);

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_node_key(ns, "gdsut-b", PMIX_LOCAL_SIZE, &kvs);
    kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
    report("the empty node's local size is zero",
           PMIX_SUCCESS == rc && NULL != kv && NULL != kv->value &&
               PMIX_UINT32 == kv->value->type && 0 == kv->value->data.uint32);
    PMIX_LIST_DESTRUCT(&kvs);

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_node_key(ns, "gdsut-b", PMIX_LOCALLDR, &kvs);
    report("the empty node has no local leader",
           PMIX_SUCCESS != rc && 0 == pmix_list_get_size(&kvs));
    PMIX_LIST_DESTRUCT(&kvs);
}

/* ------------------------------------------------------------------ */
/* derivation of per-proc info the host did not supply                  */
/* ------------------------------------------------------------------ */

/* Register a job whose node/proc maps describe every rank, but whose
 * PMIX_PROC_INFO_ARRAY entries cover only the first "ndescribed" ranks -
 * and, for those, name only PMIX_LOCAL_RANK, carrying a sentinel value
 * no derivation would ever produce. Everything else the maps imply has
 * to be filled in by the datastore. */
static pmix_status_t register_with_proc_info(const char *nspace, int nprocs,
                                             int ndescribed, uint16_t sentinel)
{
    char *noderegex = NULL, *ppnregex = NULL;
    char *ppnstr = NULL, **agg = NULL;
    char rankstr[64];
    pmix_info_t *info, *pdata;
    pmix_data_array_t *array;
    pmix_nspace_t ns;
    pmix_status_t rc;
    size_t ninfo, n;
    uint16_t lrank;
    int m;

    for (m = 0; m < nprocs; m++) {
        snprintf(rankstr, sizeof(rankstr), "%d", m);
        PMIx_Argv_append_nosize(&agg, rankstr);
    }
    ppnstr = PMIx_Argv_join(agg, ',');
    PMIx_Argv_free(agg);

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn(ppnstr, &ppnregex);
    free(ppnstr);

    ninfo = 3 + (size_t) ndescribed;
    PMIX_INFO_CREATE(info, ninfo);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    free(noderegex);
    free(ppnregex);

    n = 3;
    for (m = 0; m < ndescribed; m++) {
        PMIX_LOAD_KEY(info[n].key, PMIX_PROC_INFO_ARRAY);
        info[n].value.type = PMIX_DATA_ARRAY;
        PMIX_DATA_ARRAY_CREATE(array, 2, PMIX_INFO);
        info[n].value.data.darray = array;
        pdata = (pmix_info_t *) array->array;
        PMIX_LOAD_KEY(pdata[0].key, PMIX_RANK);
        pdata[0].value.type = PMIX_PROC_RANK;
        pdata[0].value.data.rank = (pmix_rank_t) m;
        lrank = sentinel + (uint16_t) m;
        PMIX_INFO_LOAD(&pdata[1], PMIX_LOCAL_RANK, &lrank, PMIX_UINT16);
        ++n;
    }

    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, nprocs, info, ninfo, NULL, NULL);
    PMIX_INFO_FREE(info, ninfo);
    return rc;
}

/* Fetch one key for one rank as a number. Returns false if the key is
 * absent, which is the failure mode these cases are about. */
static bool fetch_number(const char *nspace, pmix_rank_t rank,
                         const char *key, uint32_t *out)
{
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool found = false;

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_key(nspace, rank, key, &kvs);
    kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
    if (PMIX_SUCCESS == rc && NULL != kv && NULL != kv->value) {
        found = (PMIX_SUCCESS == PMIx_Value_get_number(kv->value, out, PMIX_UINT32));
    }
    PMIX_LIST_DESTRUCT(&kvs);
    return found;
}

static void check_number(const char *what, const char *nspace, pmix_rank_t rank,
                         const char *key, uint32_t expect)
{
    uint32_t got = UINT32_MAX;
    char label[200];
    bool found;

    found = fetch_number(nspace, rank, key, &got);
    snprintf(label, sizeof(label), "%s", what);
    report(label, found && got == expect);
    if (!found) {
        fprintf(stdout, "        (%s for rank %u: not found)\n", key, rank);
    } else if (got != expect) {
        fprintf(stdout, "        (%s for rank %u: got %u, expected %u)\n",
                key, rank, got, expect);
    }
}

/* The datastore derives PMIX_HOSTNAME, PMIX_NODEID, PMIX_LOCAL_RANK and
 * PMIX_NODE_RANK for each rank from the node and proc maps. Those values
 * are assumptions, so anything the host stated itself in a
 * PMIX_PROC_INFO_ARRAY must win - but the decision has to be made per
 * rank and per key.
 *
 * It used to be made once for the whole job: a single proc-info array
 * anywhere in the array set a flag that suppressed the derivation of
 * nodeid, local rank and node rank for *every* rank. A host that
 * described one proc lost those three keys for all the others, and a
 * host that described every proc but named only some of the keys lost
 * the rest for all of them - PMIx_Get returning PMIX_ERR_NOT_FOUND, with
 * no fallback, since the node-info fallback in fetch applies only to
 * wildcard ranks. PMIX_HOSTNAME was stored outside the same gate, so it
 * was the one key that survived - and, conversely, the one key a host
 * could not state for itself without having it overwritten. */
static void test_derived_proc_info(void)
{
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_status_t rc;
    const uint16_t sentinel = 100;

    fprintf(stdout, "\n-- per-proc info derived from the maps --\n");

    /* two ranks, only rank 0 described */
    rc = register_with_proc_info("gds-derive-partial", 2, 1, sentinel);
    report("job with proc info for some ranks is accepted", registered(rc));
    if (registered(rc)) {
        /* the described rank keeps what the host said... */
        check_number("host-supplied local rank survives derivation",
                     "gds-derive-partial", 0, PMIX_LOCAL_RANK, sentinel);
        /* ...and still gets the keys the host did not name */
        check_number("described rank still gets a derived node rank",
                     "gds-derive-partial", 0, PMIX_NODE_RANK, 0);
        check_number("described rank still gets a derived nodeid",
                     "gds-derive-partial", 0, PMIX_NODEID, 0);

        /* the rank the host never mentioned gets the whole set */
        check_number("undescribed rank gets a derived local rank",
                     "gds-derive-partial", 1, PMIX_LOCAL_RANK, 1);
        check_number("undescribed rank gets a derived node rank",
                     "gds-derive-partial", 1, PMIX_NODE_RANK, 1);
        check_number("undescribed rank gets a derived nodeid",
                     "gds-derive-partial", 1, PMIX_NODEID, 0);

        PMIX_CONSTRUCT(&kvs, pmix_list_t);
        rc = fetch_key("gds-derive-partial", 1, PMIX_HOSTNAME, &kvs);
        kv = (pmix_kval_t *) pmix_list_get_first(&kvs);
        report("undescribed rank gets a derived hostname",
               PMIX_SUCCESS == rc && NULL != kv && NULL != kv->value &&
                   PMIX_STRING == kv->value->type &&
                   NULL != kv->value->data.string &&
                   0 == strcmp(kv->value->data.string, pmix_globals.hostname));
        PMIX_LIST_DESTRUCT(&kvs);
    }

    /* every rank described, but none of them named a node rank */
    rc = register_with_proc_info("gds-derive-full", 2, 2, sentinel);
    report("job with proc info for every rank is accepted", registered(rc));
    if (registered(rc)) {
        check_number("rank 0 keeps its host-supplied local rank",
                     "gds-derive-full", 0, PMIX_LOCAL_RANK, sentinel);
        check_number("rank 1 keeps its host-supplied local rank",
                     "gds-derive-full", 1, PMIX_LOCAL_RANK, sentinel + 1);
        check_number("rank 0 gets the node rank the host omitted",
                     "gds-derive-full", 0, PMIX_NODE_RANK, 0);
        check_number("rank 1 gets the node rank the host omitted",
                     "gds-derive-full", 1, PMIX_NODE_RANK, 1);
    }
}

/* ------------------------------------------------------------------ */
/* malformed job-level input                                            */
/* ------------------------------------------------------------------ */

static void test_malformed_job_info(void)
{
    pmix_info_t *info, *iptr;
    pmix_data_array_t *array;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t nodeid = 7;
    int nprocs = 1;
    pmix_list_t kvs;

    fprintf(stdout, "\n-- malformed job-level input --\n");

    /* two node maps for one job is not allowed. The rejection has to
     * unwind through the same exit that frees the argv arrays already
     * parsed out of the first map. */
    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, pmix_globals.hostname, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, pmix_globals.hostname, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, "gds-dup-nodemap");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 3, NULL, NULL);
    report("a repeated PMIX_NODE_MAP is rejected", PMIX_ERR_BAD_PARAM == rc);
    PMIX_INFO_FREE(info, 3);

    /* a node map of a type that is neither a regex nor a string */
    PMIX_INFO_CREATE(info, 2);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, &nodeid, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, "gds-badtype-nodemap");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 2, NULL, NULL);
    report("a PMIX_NODE_MAP of the wrong type is rejected",
           PMIX_ERR_TYPE_MISMATCH == rc);
    PMIX_INFO_FREE(info, 2);

    /* a PMIX_NODE_INFO_ARRAY may identify its node by nodeid alone, so
     * the stored node carries no hostname. A later hostname-qualified
     * lookup then compares against that missing name. */
    PMIX_INFO_CREATE(info, 2);
    PMIX_INFO_CREATE(iptr, 2);
    PMIX_INFO_LOAD(&iptr[0], PMIX_NODEID, &nodeid, PMIX_UINT32);
    PMIX_INFO_LOAD(&iptr[1], PMIX_NODE_SIZE, &nprocs, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(array, 2, PMIX_INFO);
    memcpy(array->array, iptr, 2 * sizeof(pmix_info_t));
    free(iptr);
    PMIX_LOAD_KEY(info[0].key, PMIX_NODE_INFO_ARRAY);
    info[0].value.type = PMIX_DATA_ARRAY;
    info[0].value.data.darray = array;
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, "gds-nodeid-only");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 2, NULL, NULL);
    report("a node identified by nodeid alone is accepted", registered(rc));
    if (!registered(rc)) {
        fprintf(stdout, "        (register_nspace: %s)\n", PMIx_Error_string(rc));
    }
    PMIX_INFO_FREE(info, 2);

    if (registered(rc)) {
        pmix_cb_t cb;
        pmix_proc_t proc;
        pmix_info_t qual;
        char *other = "a-host-that-is-not-here";

        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        PMIX_LOAD_PROCID(&proc, "gds-nodeid-only", PMIX_RANK_WILDCARD);
        PMIX_INFO_LOAD(&qual, PMIX_HOSTNAME, other, PMIX_STRING);
        cb.proc = &proc;
        cb.key = PMIX_NODE_SIZE;
        cb.copy = true;
        cb.scope = PMIX_SCOPE_UNDEF;
        cb.info = &qual;
        cb.ninfo = 1;
        PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
        report("a hostname-qualified lookup against a nameless node is safe",
               PMIX_SUCCESS != rc);
        cb.key = NULL;
        cb.proc = NULL;
        cb.info = NULL;
        cb.ninfo = 0;
        PMIX_DESTRUCT(&cb);
        PMIX_INFO_DESTRUCT(&qual);
    }

    /* a PMIX_QUALIFIED_VALUE whose data array is empty: there is no
     * primary value to extract and no qualifiers to build */
    PMIX_INFO_CREATE(info, 2);
    PMIX_DATA_ARRAY_CREATE(array, 0, PMIX_INFO);
    PMIX_LOAD_KEY(info[0].key, PMIX_QUALIFIED_VALUE);
    info[0].value.type = PMIX_DATA_ARRAY;
    info[0].value.data.darray = array;
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, "gds-empty-qualified");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 2, NULL, NULL);
    report("an empty PMIX_QUALIFIED_VALUE is rejected", !registered(rc));
    PMIX_INFO_FREE(info, 2);

    /* and the store path reached by PMIx_Put must reject it too */
    {
        pmix_kval_t kv;
        pmix_value_t val;
        pmix_proc_t proc;

        PMIX_DATA_ARRAY_CREATE(array, 0, PMIX_INFO);
        val.type = PMIX_DATA_ARRAY;
        val.data.darray = array;
        kv.key = PMIX_QUALIFIED_VALUE;
        kv.value = &val;
        PMIX_LOAD_PROCID(&proc, "gds-empty-qualified", 0);
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_INTERNAL, &kv);
        report("storing an empty PMIX_QUALIFIED_VALUE is rejected",
               PMIX_SUCCESS != rc);
        PMIX_DATA_ARRAY_FREE(array);
    }

    /* a PMIX_QUALIFIED_VALUE whose data array is not an array of
     * pmix_info_t is rejected. The payload is a well-formed pmix_info_t
     * labeled with another datatype */
    {
        pmix_kval_t kv;
        pmix_value_t val;
        pmix_proc_t proc;
        pmix_info_t real;
        pmix_data_array_t mislabeled;

        PMIX_INFO_LOAD(&real, "gds-mislabeled-key", "value", PMIX_STRING);
        mislabeled.type = PMIX_UINT8;
        mislabeled.size = 1;
        mislabeled.array = &real;
        val.type = PMIX_DATA_ARRAY;
        val.data.darray = &mislabeled;
        kv.key = PMIX_QUALIFIED_VALUE;
        kv.value = &val;
        PMIX_LOAD_PROCID(&proc, "gds-empty-qualified", 0);
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_INTERNAL, &kv);
        report("a PMIX_QUALIFIED_VALUE that is not an array of pmix_info_t is rejected",
               PMIX_SUCCESS != rc);
        PMIX_INFO_DESTRUCT(&real);
    }

    /* nothing above should have left the datastore unusable */
    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_key("gds-nodeid-only", PMIX_RANK_WILDCARD, PMIX_JOB_SIZE, &kvs);
    report("the datastore still answers after the rejected input",
           PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&kvs));
    PMIX_LIST_DESTRUCT(&kvs);
}

/* values of one key, each for a process of its own */
static void qualified_many(size_t n, void *arg)
{
    pmix_hash_table_t table;
    pmix_info_t qual;
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_proc_t proc;
    uint32_t v = 7;
    size_t k;

    PMIX_HIDE_UNUSED_PARAMS(arg);
    PMIX_CONSTRUCT(&table, pmix_hash_table_t);
    pmix_hash_table_init(&table, 256);
    PMIX_VALUE_LOAD(&val, &v, PMIX_UINT32);
    PMIX_CONSTRUCT(&kv, pmix_kval_t);
    kv.key = (char *) "gds.uq.key";
    kv.value = &val;
    for (k = 0; k < n; k++) {
        PMIX_LOAD_PROCID(&proc, "gds-qualified-many", k);
        PMIX_INFO_LOAD(&qual, "gds.uq.qual", &proc, PMIX_PROC);
        PMIX_INFO_SET_QUALIFIER(&qual);
        if (PMIX_SUCCESS != pmix_hash_store(&table, 0, &kv, &qual, 1, NULL)) {
            ++nfail;
        }
        PMIX_INFO_DESTRUCT(&qual);
    }
    pmix_hash_remove_data(&table, PMIX_RANK_WILDCARD, NULL, NULL);
    PMIX_DESTRUCT(&table);
}

static void test_qualified_many(void)
{
    report("the cost of storing a key for many processes follows their number",
           cost_follows_input("qualified by a process", qualified_many, 256, NULL));
}

/* A PMIX_QUALIFIED_VALUE is its value followed by its qualifiers, and
 * the position is what says so: an entry after the first is a qualifier
 * whether or not the sender marked it. Both modules' store_qualified()
 * marked each one and then copied the sender's entry over it, flags
 * included, so an unmarked qualifier was thrown away by
 * pmix_hash_store() - which counts only marked ones - and the value was
 * stored unqualified: a qualified fetch missed it and an unqualified one
 * found it. The library's own producer marks them (make_copy() in
 * pmix_hash.c), which is why this went unnoticed. */
static void test_qualified_unmarked(void)
{
    pmix_info_t info[2], *qarr, qual;
    pmix_data_array_t darray;
    pmix_nspace_t ns;
    pmix_status_t rc;
    pmix_list_t kvs;
    pmix_kval_t *kv;
    pmix_cb_t cb;
    pmix_proc_t proc;
    uint32_t nprocs = 1, val = 7, q = 3;
    bool right = false;

    fprintf(stdout, "\n-- an unmarked qualifier is still a qualifier --\n");

    PMIX_INFO_CREATE(qarr, 2);
    PMIX_INFO_LOAD(&qarr[0], "gds.uq.key", &val, PMIX_UINT32);
    PMIX_INFO_LOAD(&qarr[1], "gds.uq.qual", &q, PMIX_UINT32);
    darray.type = PMIX_INFO;
    darray.size = 2;
    darray.array = qarr;
    PMIX_INFO_CONSTRUCT(&info[0]);
    PMIX_LOAD_KEY(info[0].key, PMIX_QUALIFIED_VALUE);
    info[0].value.type = PMIX_DATA_ARRAY;
    info[0].value.data.darray = &darray;
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, "gds-unmarked-qual");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 2, NULL, NULL);
    report("a qualified value with an unmarked qualifier registers",
           registered(rc));
    PMIX_INFO_FREE(qarr, 2);
    PMIX_INFO_DESTRUCT(&info[1]);
    if (!registered(rc)) {
        return;
    }

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-unmarked-qual", PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&qual, "gds.uq.qual", &q, PMIX_UINT32);
    PMIX_INFO_SET_QUALIFIER(&qual);
    cb.proc = &proc;
    cb.key = "gds.uq.key";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.info = &qual;
    cb.ninfo = 1;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    /* a qualified entry comes back as it was stored - a
     * PMIX_QUALIFIED_VALUE, the value first (make_copy() in pmix_hash.c) */
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        pmix_info_t *iptr;
        size_t ni;

        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        right = (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE) &&
                 pmix_gds_base_info_array(kv->value, &iptr, &ni) && 2 == ni &&
                 PMIX_CHECK_KEY(&iptr[0], "gds.uq.key") &&
                 PMIX_UINT32 == iptr[0].value.type &&
                 val == iptr[0].value.data.uint32);
    }
    report("a fetch naming the qualifier finds the value", right);
    if (!right) {
        fprintf(stdout, "        (%s, %zu values)\n", PMIx_Error_string(rc),
                pmix_list_get_size(&cb.kvs));
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&qual);

    PMIX_CONSTRUCT(&kvs, pmix_list_t);
    rc = fetch_key("gds-unmarked-qual", PMIX_RANK_WILDCARD, "gds.uq.key", &kvs);
    report("a fetch without the qualifier does not",
           PMIX_SUCCESS != rc || 0 == pmix_list_get_size(&kvs));
    PMIX_LIST_DESTRUCT(&kvs);

    PMIx_server_deregister_nspace(ns, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* *_INFO_ARRAY values whose elements are not pmix_info_t               */
/* ------------------------------------------------------------------ */

/* Every *_INFO_ARRAY key is documented as a PMIX_DATA_ARRAY of
 * PMIX_INFO, but nothing makes it one: the element type travels with the
 * array, and an array of anything else is allocated at that type's width.
 * The datastore checked that a value WAS a data array and then walked it
 * as pmix_info_t whatever it held.
 *
 * The in-process cases below label a block that really does hold one
 * well-formed pmix_info_t as an array of one PMIX_UINT8. That keeps the
 * unfixed read in bounds - it finds a perfectly good info and stores it -
 * so a library that does not check the element type registers the job,
 * which is the assertion, rather than reading outside the block.
 * The wire cases cannot borrow a block - the unpacker allocates what the
 * label says - so they use an element type wider than pmix_info_t; see
 * pack_pdata_as_info(). */
static pmix_status_t register_mislabeled(const char *nsname, const char *key,
                                         pmix_info_t *real)
{
    pmix_info_t info[2];
    pmix_data_array_t mislabeled;
    pmix_nspace_t ns;
    uint32_t nprocs = 1;
    pmix_status_t rc;

    mislabeled.type = PMIX_UINT8;
    mislabeled.size = 1;
    mislabeled.array = real;
    PMIX_INFO_CONSTRUCT(&info[0]);
    PMIX_LOAD_KEY(info[0].key, key);
    info[0].value.type = PMIX_DATA_ARRAY;
    info[0].value.data.darray = &mislabeled;
    PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(ns, nsname);
    rc = PMIx_server_register_nspace(ns, 1, info, 2, NULL, NULL);
    /* info[0] borrows the stack descriptor and the caller's info, so
     * neither is released here */
    return rc;
}

/* Pack one kval whose value is an array of ONE pmix_pdata_t built so that
 * its bytes, read as a pmix_info_t, are a well-formed info {ikey, itype,
 * zero}. A pmix_pdata_t is wider than a pmix_info_t, so an unfixed reader
 * stays inside the block the unpacker allocated and takes a perfectly good
 * info out of it - which it stores, and that is what the case asserts
 * against. (A byte array cannot do that: it holds fewer bytes than a whole
 * info, and what the reader then does could not be told apart from the
 * fixed library's refusal.)
 *
 *   info.key    lies over pdata.proc.nspace - ikey goes there
 *   info.value  lies inside pdata.key - so the key is filled up to that
 *               offset and ends with itype's low byte, its NUL being the
 *               high byte and the zeroed tail of the unpacked key the data
 *
 * The offsets are computed rather than assumed; a layout this does
 * not fit reports PMIX_ERR_NOT_SUPPORTED and the case is skipped. */
static pmix_status_t pack_pdata_as_info(pmix_buffer_t *buf, const char *key,
                                         const char *ikey, pmix_data_type_t itype)
{
    const size_t koff = offsetof(pmix_pdata_t, key);
    const size_t voff = offsetof(pmix_info_t, value) + offsetof(pmix_value_t, type);
    pmix_data_type_t t = itype;
    const unsigned char *tb = (const unsigned char *) &t;
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_data_array_t darray;
    pmix_pdata_t pd;
    bool flag = true;
    pmix_status_t rc;

    if (sizeof(pmix_pdata_t) < sizeof(pmix_info_t) ||
        0 != offsetof(pmix_info_t, key) || 0 != offsetof(pmix_pdata_t, proc) ||
        strlen(ikey) >= PMIX_MAX_NSLEN || voff <= koff ||
        voff - koff + 2 > PMIX_MAX_KEYLEN ||
        sizeof(t) != 2 || 0 == tb[0] || 0 != tb[1]) {
        return PMIX_ERR_NOT_SUPPORTED;
    }
    PMIX_PDATA_CONSTRUCT(&pd);
    PMIX_LOAD_PROCID(&pd.proc, ikey, 0);
    memset(pd.key, 'x', voff - koff);
    pd.key[voff - koff] = (char) tb[0];
    pd.key[voff - koff + 1] = '\0';
    PMIX_VALUE_LOAD(&pd.value, &flag, PMIX_BOOL);

    darray.type = PMIX_PDATA;
    darray.size = 1;
    darray.array = &pd;
    val.type = PMIX_DATA_ARRAY;
    val.data.darray = &darray;
    kv.key = (char *) key;
    kv.value = &val;
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &kv, 1, PMIX_KVAL);
    PMIX_PDATA_DESTRUCT(&pd);
    return rc;
}

static void test_mislabeled_info_arrays(void)
{
    pmix_info_t real, outer;
    pmix_data_array_t mislabeled, wrapper;
    pmix_status_t rc;
    pmix_nspace_t ns;
    uint32_t u32 = 0, sid = 77, nprocs = 1;
    pmix_rank_t rank = 0;
    char *hostname = "gds-test-host";

    fprintf(stdout, "\n-- *_INFO_ARRAY of another element type --\n");

    PMIX_INFO_LOAD(&real, PMIX_HOSTNAME, hostname, PMIX_STRING);
    rc = register_mislabeled("gds-mislabeled-node", PMIX_NODE_INFO_ARRAY, &real);
    report("a PMIX_NODE_INFO_ARRAY that is not of PMIX_INFO is rejected",
           !registered(rc));
    PMIX_INFO_DESTRUCT(&real);

    PMIX_INFO_LOAD(&real, PMIX_APPNUM, &u32, PMIX_UINT32);
    rc = register_mislabeled("gds-mislabeled-app", PMIX_APP_INFO_ARRAY, &real);
    report("a PMIX_APP_INFO_ARRAY that is not of PMIX_INFO is rejected",
           !registered(rc));

    PMIX_INFO_LOAD(&real, PMIX_SESSION_ID, &sid, PMIX_UINT32);
    rc = register_mislabeled("gds-mislabeled-session", PMIX_SESSION_INFO_ARRAY, &real);
    report("a PMIX_SESSION_INFO_ARRAY that is not of PMIX_INFO is rejected",
           !registered(rc));

    PMIX_INFO_LOAD(&real, PMIX_RANK, &rank, PMIX_PROC_RANK);
    rc = register_mislabeled("gds-mislabeled-proc", PMIX_PROC_INFO_ARRAY, &real);
    report("a PMIX_PROC_INFO_ARRAY that is not of PMIX_INFO is rejected",
           !registered(rc));

    PMIX_INFO_LOAD(&real, "gds.test.mislabeled", &u32, PMIX_UINT32);
    rc = register_mislabeled("gds-mislabeled-job", PMIX_JOB_INFO_ARRAY, &real);
    report("a PMIX_JOB_INFO_ARRAY that is not of PMIX_INFO is rejected",
           !registered(rc));

    /* the same, one level down: a well-formed job array carrying a
     * mislabeled node array */
    PMIX_INFO_LOAD(&real, PMIX_HOSTNAME, hostname, PMIX_STRING);
    mislabeled.type = PMIX_UINT8;
    mislabeled.size = 1;
    mislabeled.array = &real;
    PMIX_INFO_CONSTRUCT(&outer);
    PMIX_LOAD_KEY(outer.key, PMIX_NODE_INFO_ARRAY);
    outer.value.type = PMIX_DATA_ARRAY;
    outer.value.data.darray = &mislabeled;
    wrapper.type = PMIX_INFO;
    wrapper.size = 1;
    wrapper.array = &outer;
    {
        pmix_info_t info[2];

        PMIX_INFO_CONSTRUCT(&info[0]);
        PMIX_LOAD_KEY(info[0].key, PMIX_JOB_INFO_ARRAY);
        info[0].value.type = PMIX_DATA_ARRAY;
        info[0].value.data.darray = &wrapper;
        PMIX_INFO_LOAD(&info[1], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
        PMIX_LOAD_NSPACE(ns, "gds-mislabeled-nested");
        rc = PMIx_server_register_nspace(ns, 1, info, 2, NULL, NULL);
    }
    report("a mislabeled node array inside a job array is rejected",
           !registered(rc));
    PMIX_INFO_DESTRUCT(&real);

    /* PMIx_Put's store path expands a proc array too */
    {
        pmix_kval_t kv;
        pmix_value_t val;
        pmix_proc_t proc;

        PMIX_INFO_LOAD(&real, PMIX_RANK, &rank, PMIX_PROC_RANK);
        mislabeled.type = PMIX_UINT8;
        mislabeled.size = 1;
        mislabeled.array = &real;
        val.type = PMIX_DATA_ARRAY;
        val.data.darray = &mislabeled;
        kv.key = PMIX_PROC_INFO_ARRAY;
        kv.value = &val;
        PMIX_LOAD_PROCID(&proc, "gds-nodeid-only", 0);
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_INTERNAL, &kv);
        report("storing a PMIX_PROC_INFO_ARRAY that is not of PMIX_INFO is rejected",
               PMIX_SUCCESS != rc);
    }

    /* An update to a registered job (nlocalprocs < 0) takes its proc and
     * job arrays apart in the server before the datastore sees them. A
     * proc array that is not of infos is refused; a job array that is not
     * is skipped, as one carrying no array at all already was - either
     * way nothing in it may be stored. */
    {
        pmix_info_t upd;
        pmix_list_t kvs;

        mislabeled.type = PMIX_UINT8;
        mislabeled.size = 1;
        mislabeled.array = &real;
        PMIX_INFO_CONSTRUCT(&upd);
        PMIX_LOAD_KEY(upd.key, PMIX_PROC_INFO_ARRAY);
        upd.value.type = PMIX_DATA_ARRAY;
        upd.value.data.darray = &mislabeled;
        PMIX_LOAD_NSPACE(ns, "gds-nodeid-only");
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        report("an update whose PMIX_PROC_INFO_ARRAY is not of PMIX_INFO is rejected",
               !registered(rc));
        PMIX_INFO_DESTRUCT(&real);

        PMIX_INFO_LOAD(&real, "gds.test.upd-mislabeled", &u32, PMIX_UINT32);
        PMIX_LOAD_KEY(upd.key, PMIX_JOB_INFO_ARRAY);
        rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
        PMIX_CONSTRUCT(&kvs, pmix_list_t);
        rc = fetch_key("gds-nodeid-only", PMIX_RANK_WILDCARD,
                       "gds.test.upd-mislabeled", &kvs);
        report("an update whose PMIX_JOB_INFO_ARRAY is not of PMIX_INFO stores nothing",
               PMIX_SUCCESS != rc || 0 == pmix_list_get_size(&kvs));
        PMIX_LIST_DESTRUCT(&kvs);
        PMIX_INFO_DESTRUCT(&real);
        PMIX_INFO_LOAD(&real, PMIX_RANK, &rank, PMIX_PROC_RANK);
    }

    /* What a client takes off the wire. A server here is its own
     * "server" (pmix_client_globals.myserver is mypeer), so the client
     * halves can be driven directly. */
    PMIX_INFO_DESTRUCT(&real);
    {
        pmix_buffer_t *buf;

        buf = PMIX_NEW(pmix_buffer_t);
        rc = pack_pdata_as_info(buf, PMIX_PROC_INFO_ARRAY, PMIX_RANK, PMIX_PROC_RANK);
        if (PMIX_ERR_NOT_SUPPORTED == rc) {
            fprintf(stdout, "    SKIP  the pdata layout does not admit the wire cases\n");
            PMIX_RELEASE(buf);
            return;
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_STORE_JOB_INFO(rc, pmix_globals.mypeer, "gds-nodeid-only", buf);
        }
        report("job info carrying a pdata array as PMIX_PROC_INFO_ARRAY is rejected",
               PMIX_SUCCESS != rc);
        PMIX_RELEASE(buf);
    }
    {
        pmix_buffer_t *buf;

        buf = PMIX_NEW(pmix_buffer_t);
        rc = pack_pdata_as_info(buf, PMIX_JOB_INFO_ARRAY, "gds.test.wire-mislabeled",
                                 PMIX_UINT32);
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_ACCEPT_UPDATE(rc, pmix_globals.mypeer, buf);
        }
        report("an update carrying a pdata array as PMIX_JOB_INFO_ARRAY is rejected",
               PMIX_SUCCESS != rc);
        PMIX_RELEASE(buf);
    }
    /* the two keys that carry a packed blob, with a value that is not one,
     * and a map blob whose node entry is not a list of peers */
    {
        static const char *blobs[] = {PMIX_PROC_BLOB, PMIX_MAP_BLOB};
        pmix_buffer_t *buf, map;
        pmix_kval_t kv;
        pmix_value_t val;
        size_t one = 1, m;

        for (m = 0; m < 2; m++) {
            buf = PMIX_NEW(pmix_buffer_t);
            val.type = PMIX_UINT32;
            val.data.uint32 = 7;
            kv.key = (char *) blobs[m];
            kv.value = &val;
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &kv, 1, PMIX_KVAL);
            if (PMIX_SUCCESS == rc) {
                PMIX_GDS_STORE_JOB_INFO(rc, pmix_globals.mypeer, "gds-nodeid-only", buf);
            }
            report(0 == m ? "job info whose PMIX_PROC_BLOB is not a byte object is rejected"
                          : "job info whose PMIX_MAP_BLOB is not a byte object is rejected",
                   PMIX_ERR_TYPE_MISMATCH == rc);
            PMIX_RELEASE(buf);
        }

        PMIX_CONSTRUCT(&map, pmix_buffer_t);
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &map, &one, 1, PMIX_SIZE);
        if (PMIX_SUCCESS == rc) {
            val.type = PMIX_UINT32;
            val.data.uint32 = 7;
            kv.key = "gds-map-node";
            kv.value = &val;
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &map, &kv, 1, PMIX_KVAL);
        }
        buf = PMIX_NEW(pmix_buffer_t);
        if (PMIX_SUCCESS == rc) {
            val.type = PMIX_BYTE_OBJECT;
            PMIX_UNLOAD_BUFFER(&map, val.data.bo.bytes, val.data.bo.size);
            kv.key = PMIX_MAP_BLOB;
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &kv, 1, PMIX_KVAL);
            PMIX_BYTE_OBJECT_DESTRUCT(&val.data.bo);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_STORE_JOB_INFO(rc, pmix_globals.mypeer, "gds-nodeid-only", buf);
        }
        report("job info whose PMIX_MAP_BLOB gives a node something other than a peer list "
               "is rejected", PMIX_ERR_TYPE_MISMATCH == rc);
        PMIX_RELEASE(buf);
        PMIX_DESTRUCT(&map);
    }
}

/* ------------------------------------------------------------------ */
/* store/fetch scope routing                                            */
/* ------------------------------------------------------------------ */

static pmix_status_t store_one(const char *nspace, pmix_rank_t rank,
                               pmix_scope_t scope, const char *key,
                               const char *value)
{
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_proc_t proc;
    pmix_status_t rc;

    val.type = PMIX_STRING;
    val.data.string = (char *) value;
    kv.key = (char *) key;
    kv.value = &val;
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, &kv);
    return rc;
}

static pmix_status_t fetch_scoped(const char *nspace, pmix_rank_t rank,
                                  pmix_scope_t scope, const char *key,
                                  char **result)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    *result = NULL;
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = scope;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    /* pmix_list_get_first() returns the list's SENTINEL when the list is
     * empty, never NULL - so the "NULL != kv" below is not the guard it
     * looks like, and reading kv->value off the sentinel is a read of
     * whatever happens to sit there. Several cases here fetch nothing on
     * purpose (EXISTS_OUTSIDE_SCOPE drains what it found, NOT_FOUND
     * never had any), so this is reached routinely. It survived only
     * because the bytes were harmless; under -fsanitize=address it is a
     * SEGV on address 0x1, and a change to an unrelated static made it
     * fault in an ordinary build too. Ask the list whether it has
     * anything first. */
    if (!pmix_list_is_empty(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv && NULL != kv->value && PMIX_STRING == kv->value->type &&
            NULL != kv->value->data.string) {
            *result = strdup(kv->value->data.string);
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return rc;
}

static void test_scope_routing(void)
{
    const char *ns = "gds-scopes";
    pmix_status_t rc;
    char *got = NULL;
    int nprocs = 2;
    pmix_info_t info;
    pmix_nspace_t nsp;

    fprintf(stdout, "\n-- store/fetch scope routing --\n");

    PMIX_INFO_LOAD(&info, PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(nsp, ns);
    rc = PMIx_server_register_nspace(nsp, nprocs, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    report("scope-test nspace registers", registered(rc));
    if (!registered(rc)) {
        fprintf(stdout, "        (register_nspace: %s)\n", PMIx_Error_string(rc));
        return;
    }

    rc = store_one(ns, 0, PMIX_LOCAL, "gds.local", "L");
    report("a PMIX_LOCAL value stores", PMIX_SUCCESS == rc);
    rc = store_one(ns, 0, PMIX_REMOTE, "gds.remote", "R");
    report("a PMIX_REMOTE value stores", PMIX_SUCCESS == rc);
    rc = store_one(ns, 0, PMIX_GLOBAL, "gds.global", "G");
    report("a PMIX_GLOBAL value stores", PMIX_SUCCESS == rc);
    rc = store_one(ns, 0, PMIX_INTERNAL, "gds.internal", "I");
    report("a PMIX_INTERNAL value stores", PMIX_SUCCESS == rc);

    rc = fetch_scoped(ns, 0, PMIX_LOCAL, "gds.local", &got);
    report("a local value is found in local scope",
           PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, "L"));
    free(got);

    rc = fetch_scoped(ns, 0, PMIX_REMOTE, "gds.remote", &got);
    report("a remote value is found in remote scope",
           PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, "R"));
    free(got);

    /* a global value is held once, and either scope finds it */
    rc = fetch_scoped(ns, 0, PMIX_LOCAL, "gds.global", &got);
    report("a global value is found in local scope",
           PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, "G"));
    free(got);
    rc = fetch_scoped(ns, 0, PMIX_REMOTE, "gds.global", &got);
    report("a global value is found in remote scope",
           PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, "G"));
    free(got);

    /* asking for a local-scope value in remote scope must say so rather
     * than leaving the caller to time out waiting for data that is
     * already present under a different scope */
    rc = fetch_scoped(ns, 0, PMIX_REMOTE, "gds.local", &got);
    report("a local value asked for remotely reports EXISTS_OUTSIDE_SCOPE",
           PMIX_ERR_EXISTS_OUTSIDE_SCOPE == rc);
    free(got);

    rc = fetch_scoped(ns, 0, PMIX_LOCAL, "gds.remote", &got);
    report("a remote value asked for locally reports EXISTS_OUTSIDE_SCOPE",
           PMIX_ERR_EXISTS_OUTSIDE_SCOPE == rc);
    free(got);

    rc = fetch_scoped(ns, 0, PMIX_SCOPE_UNDEF, "gds.nosuchkey", &got);
    report("an absent key reports NOT_FOUND", PMIX_ERR_NOT_FOUND == rc);
    free(got);
}

/* ------------------------------------------------------------------ */
/* one copy of each value                                               */
/* ------------------------------------------------------------------ */

/* One read through the module's fetch. "exact" and "vis" set the cb
 * flags; "host", if not NULL, qualifies the read with PMIX_HOSTNAME. A
 * keyed read returns the first value as a string (unwrapping a qualified
 * one); *count, if not NULL, gets how many results carry "key" - for a
 * NULL-key read, "countkey". */
typedef struct {
    pmix_rank_t rank;
    pmix_scope_t scope;
    bool exact;
    bool vis;    /* under the visibility rule, as a client's own get is */
    const char *host;
    const char *countkey;
} onecopy_read_t;

/* This process is a server, and a server never applies the visibility
 * rule to its own gets - so under the rule, the fetch is answering one of
 * its clients. A case that sets oc_client_view reads as a client reads
 * its own data instead: the fetch runs on this thread, and the server bit
 * is cleared for it alone. */
static bool oc_client_view = false;
static pmix_proc_type_t oc_saved_type;

static void oc_begin_client_view(void)
{
    if (oc_client_view) {
        oc_saved_type = pmix_globals.mypeer->proc_type;
        pmix_globals.mypeer->proc_type.type &= ~PMIX_PROC_SERVER;
    }
}

static void oc_end_client_view(void)
{
    if (oc_client_view) {
        pmix_globals.mypeer->proc_type = oc_saved_type;
    }
}

static pmix_status_t oc_read(const char *nspace, const onecopy_read_t *r, const char *key,
                             char **result, int *count)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_info_t qual, *iptr;
    pmix_value_t *v;
    pmix_status_t rc;
    const char *want = (NULL != key) ? key : r->countkey;
    size_t sz;

    if (NULL != result) {
        *result = NULL;
    }
    if (NULL != count) {
        *count = 0;
    }
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, r->rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = r->scope;
    cb.scope_exact = r->exact;
    cb.get_visibility = r->vis;
    oc_begin_client_view();
    if (NULL != r->host) {
        PMIX_INFO_LOAD(&qual, PMIX_HOSTNAME, r->host, PMIX_STRING);
        PMIX_INFO_SET_QUALIFIER(&qual);
        cb.info = &qual;
        cb.ninfo = 1;
    }
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    oc_end_client_view();
    PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
        v = kv->value;
        if (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
            if (!pmix_gds_base_info_array(kv->value, &iptr, &sz) || 0 == sz) {
                continue;
            }
            if (NULL == want || !PMIX_CHECK_KEY(&iptr[0], want)) {
                continue;
            }
            v = &iptr[0].value;
        } else if (NULL == want || !PMIX_CHECK_KEY(kv, want)) {
            continue;
        }
        if (NULL != count) {
            ++(*count);
        }
        if (NULL != result && NULL == *result && NULL != v && PMIX_STRING == v->type &&
            NULL != v->data.string) {
            *result = strdup(v->data.string);
        }
    }
    if (NULL != r->host) {
        PMIX_INFO_DESTRUCT(&qual);
        cb.info = NULL;
        cb.ninfo = 0;
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return rc;
}

/* is the keyed read "want" (NULL: found nothing) */
static bool oc_is(const char *nspace, pmix_rank_t rank, pmix_scope_t scope, bool exact,
                  const char *host, const char *key, const char *want)
{
    onecopy_read_t r = {rank, scope, exact, false, host, NULL};
    char *got = NULL;
    pmix_status_t rc;
    bool ok;

    rc = oc_read(nspace, &r, key, &got, NULL);
    if (NULL == want) {
        ok = (NULL == got && PMIX_SUCCESS != rc);
    } else {
        ok = (PMIX_SUCCESS == rc && NULL != got && 0 == strcmp(got, want));
    }
    free(got);
    return ok;
}

/* copies of "key" for "rank" across every table: a NULL-key PMIX_GLOBAL
 * read gathers all four */
static int oc_copies(const char *nspace, pmix_rank_t rank, const char *key)
{
    onecopy_read_t r = {rank, PMIX_GLOBAL, false, false, NULL, key};
    int n;

    (void) oc_read(nspace, &r, NULL, NULL, &n);
    return n;
}

/* A qualified value: "key" qualified by PMIX_HOSTNAME "host" and, if
 * nodeid is not UINT32_MAX, by PMIX_NODEID too. With "into" set, the
 * kval is built there (the caller destructs iarr) and not stored. */
static pmix_info_t oc_iarr[3];
static pmix_data_array_t oc_darray;
static pmix_value_t oc_val;

static void oc_build_qual(pmix_kval_t *kv, const char *key, const char *host, uint32_t nodeid,
                          const char *value)
{
    size_t n = 2;

    PMIX_INFO_LOAD(&oc_iarr[0], key, value, PMIX_STRING);
    PMIX_INFO_LOAD(&oc_iarr[1], PMIX_HOSTNAME, host, PMIX_STRING);
    PMIX_INFO_SET_QUALIFIER(&oc_iarr[1]);
    if (UINT32_MAX != nodeid) {
        PMIX_INFO_LOAD(&oc_iarr[2], PMIX_NODEID, &nodeid, PMIX_UINT32);
        PMIX_INFO_SET_QUALIFIER(&oc_iarr[2]);
        n = 3;
    }
    oc_darray.type = PMIX_INFO;
    oc_darray.size = n;
    oc_darray.array = oc_iarr;
    oc_val.type = PMIX_DATA_ARRAY;
    oc_val.data.darray = &oc_darray;
    kv->key = PMIX_QUALIFIED_VALUE;
    kv->value = &oc_val;
}

static void oc_free_qual(void)
{
    for (size_t n = 0; n < oc_darray.size; n++) {
        PMIX_INFO_DESTRUCT(&oc_iarr[n]);
    }
}

static pmix_status_t oc_store_qual2(const char *nspace, pmix_rank_t rank, pmix_scope_t scope,
                                    const char *key, const char *host, uint32_t nodeid,
                                    const char *value)
{
    pmix_kval_t kv;
    pmix_proc_t proc;
    pmix_status_t rc;

    oc_build_qual(&kv, key, host, nodeid, value);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, &kv);
    oc_free_qual();
    return rc;
}

static pmix_status_t oc_store_qual(const char *nspace, pmix_rank_t rank, pmix_scope_t scope,
                                   const char *key, const char *host, const char *value)
{
    return oc_store_qual2(nspace, rank, scope, key, host, UINT32_MAX, value);
}

static void test_one_copy(void)
{
    const char *ns = "gds-onecopy";
    const char *me = pmix_globals.myid.nspace;
    const pmix_rank_t myrank = pmix_globals.myid.rank;
    onecopy_read_t r;
    pmix_status_t rc;
    char *got = NULL;
    int nprocs = 4, n;
    pmix_info_t info;
    pmix_nspace_t nsp;

    fprintf(stdout, "\n-- one copy of each value --\n");

    PMIX_INFO_LOAD(&info, PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_NSPACE(nsp, ns);
    rc = PMIx_server_register_nspace(nsp, nprocs, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    report("one-copy nspace registers", registered(rc));
    if (!registered(rc)) {
        return;
    }

    /* a global value: one copy, read at every scope */
    store_one(ns, 0, PMIX_GLOBAL, "oc.g", "G");
    report("a global value is held once", 1 == oc_copies(ns, 0, "oc.g"));
    report("...read at local scope", oc_is(ns, 0, PMIX_LOCAL, false, NULL, "oc.g", "G"));
    report("...read at remote scope", oc_is(ns, 0, PMIX_REMOTE, false, NULL, "oc.g", "G"));
    report("...read with no scope", oc_is(ns, 0, PMIX_SCOPE_UNDEF, false, NULL, "oc.g", "G"));
    report("...an exact global read finds it",
           oc_is(ns, 0, PMIX_GLOBAL, true, NULL, "oc.g", "G"));
    report("...an exact local read does not",
           oc_is(ns, 0, PMIX_LOCAL, true, NULL, "oc.g", NULL));
    report("...an exact remote read does not",
           oc_is(ns, 0, PMIX_REMOTE, true, NULL, "oc.g", NULL));
    r = (onecopy_read_t){0, PMIX_LOCAL, false, false, NULL, "oc.g"};
    (void) oc_read(ns, &r, NULL, NULL, &n);
    report("...a NULL-key local read returns it once", 1 == n);
    r.scope = PMIX_REMOTE;
    (void) oc_read(ns, &r, NULL, NULL, &n);
    report("...a NULL-key remote read returns it once", 1 == n);
    r = (onecopy_read_t){0, PMIX_SCOPE_UNDEF, false, true, NULL, NULL};
    report("...a get finds it", PMIX_SUCCESS == oc_read(ns, &r, "oc.g", &got, &n) &&
                                    NULL != got && 0 == strcmp(got, "G") && 1 == n);
    free(got);
    got = NULL;
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_SCOPE_UNDEF, false, true, NULL, NULL};
    report("...a get from any rank finds it",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.g", &got, &n) && NULL != got &&
               0 == strcmp(got, "G") && 1 == n);
    free(got);
    got = NULL;
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_SCOPE_UNDEF, false, true, NULL, "oc.g"};
    (void) oc_read(ns, &r, NULL, NULL, &n);
    report("...a get of everything from every rank has it once", 1 == n);

    /* a local put over a global one: this node sees the new value, the
     * others still see the global one */
    store_one(ns, 0, PMIX_LOCAL, "oc.g", "L");
    report("a local put over a global value: two values", 2 == oc_copies(ns, 0, "oc.g"));
    report("...local scope reads the local one",
           oc_is(ns, 0, PMIX_LOCAL, false, NULL, "oc.g", "L"));
    report("...remote scope still reads the global one",
           oc_is(ns, 0, PMIX_REMOTE, false, NULL, "oc.g", "G"));
    report("...which is now held as remote",
           oc_is(ns, 0, PMIX_REMOTE, true, NULL, "oc.g", "G") &&
               oc_is(ns, 0, PMIX_GLOBAL, true, NULL, "oc.g", NULL));

    /* a global put over both: one value again */
    store_one(ns, 0, PMIX_GLOBAL, "oc.g", "G2");
    report("a global put over local and remote: one value", 1 == oc_copies(ns, 0, "oc.g"));
    report("...read at both scopes", oc_is(ns, 0, PMIX_LOCAL, false, NULL, "oc.g", "G2") &&
                                         oc_is(ns, 0, PMIX_REMOTE, false, NULL, "oc.g", "G2"));

    /* the mirror image */
    store_one(ns, 0, PMIX_REMOTE, "oc.g", "R");
    report("a remote put over a global value: local scope keeps the global one",
           oc_is(ns, 0, PMIX_LOCAL, false, NULL, "oc.g", "G2") &&
               oc_is(ns, 0, PMIX_LOCAL, true, NULL, "oc.g", "G2"));
    report("...remote scope reads the remote one",
           oc_is(ns, 0, PMIX_REMOTE, false, NULL, "oc.g", "R"));

    /* deleting one side of a global value leaves the other */
    store_one(ns, 1, PMIX_GLOBAL, "oc.d", "D");
    store_one(ns, 1, PMIX_DEL_LOCAL, "oc.d", NULL);
    report("DEL_LOCAL of a global value: local scope no longer sees it",
           oc_is(ns, 1, PMIX_LOCAL, false, NULL, "oc.d", NULL));
    report("...remote scope still does, held as remote",
           oc_is(ns, 1, PMIX_REMOTE, false, NULL, "oc.d", "D") &&
               oc_is(ns, 1, PMIX_REMOTE, true, NULL, "oc.d", "D") &&
               1 == oc_copies(ns, 1, "oc.d"));
    store_one(ns, 1, PMIX_GLOBAL, "oc.d", "D");
    store_one(ns, 1, PMIX_DEL_REMOTE, "oc.d", NULL);
    report("DEL_REMOTE of a global value: local scope still sees it",
           oc_is(ns, 1, PMIX_LOCAL, true, NULL, "oc.d", "D") &&
               oc_is(ns, 1, PMIX_REMOTE, false, NULL, "oc.d", NULL) &&
               1 == oc_copies(ns, 1, "oc.d"));
    store_one(ns, 1, PMIX_LOCAL, "oc.d", "DL");
    store_one(ns, 1, PMIX_REMOTE, "oc.d", "DR");
    store_one(ns, 1, PMIX_DEL_GLOBAL, "oc.d", NULL);
    report("DEL_GLOBAL of a local and a remote value takes out both",
           0 == oc_copies(ns, 1, "oc.d"));
    store_one(ns, 1, PMIX_GLOBAL, "oc.d", "D");
    store_one(ns, 1, PMIX_DEL_GLOBAL, "oc.d", NULL);
    report("DEL_GLOBAL takes it out everywhere", 0 == oc_copies(ns, 1, "oc.d"));

    /* qualified values follow the same rule, and are not the plain one */
    oc_store_qual(ns, 2, PMIX_GLOBAL, "oc.q", "hostA", "QG");
    store_one(ns, 2, PMIX_LOCAL, "oc.q", "P");
    report("a qualified global value and a plain local one are both held",
           2 == oc_copies(ns, 2, "oc.q"));
    report("...the qualified one stays global",
           oc_is(ns, 2, PMIX_GLOBAL, true, "hostA", "oc.q", "QG"));
    oc_store_qual(ns, 2, PMIX_LOCAL, "oc.q", "hostA", "QL");
    report("a qualified local put over a qualified global one moves it to remote",
           oc_is(ns, 2, PMIX_LOCAL, true, "hostA", "oc.q", "QL") &&
               oc_is(ns, 2, PMIX_REMOTE, true, "hostA", "oc.q", "QG") &&
               oc_is(ns, 2, PMIX_GLOBAL, true, "hostA", "oc.q", NULL));
    report("...and leaves the plain local value",
           oc_is(ns, 2, PMIX_LOCAL, true, NULL, "oc.q", "P"));
    oc_store_qual(ns, 2, PMIX_GLOBAL, "oc.q", "hostA", "QG2");
    report("a qualified global put takes the qualified copies out of local and remote",
           2 == oc_copies(ns, 2, "oc.q") &&
               oc_is(ns, 2, PMIX_REMOTE, true, "hostA", "oc.q", NULL) &&
               oc_is(ns, 2, PMIX_LOCAL, true, NULL, "oc.q", "P"));

    /* a value is named by exactly its qualifiers: K{host} is not K{host,node} */
    oc_store_qual2(ns, 2, PMIX_GLOBAL, "oc.x", "hostA", 7, "X");
    oc_store_qual(ns, 2, PMIX_LOCAL, "oc.x", "hostA", "Z");
    report("a local put of K{host} leaves a global K{host,node} where it is",
           oc_is(ns, 2, PMIX_GLOBAL, true, "hostA", "oc.x", "X") &&
               oc_is(ns, 2, PMIX_REMOTE, true, "hostA", "oc.x", NULL));
    oc_store_qual2(ns, 2, PMIX_LOCAL, "oc.y", "hostA", 7, "Y");
    oc_store_qual(ns, 2, PMIX_GLOBAL, "oc.y", "hostA", "W");
    report("a global put of K{host} leaves a local K{host,node} where it is",
           oc_is(ns, 2, PMIX_LOCAL, true, "hostA", "oc.y", "Y"));

    /* a search of every rank at PMIX_GLOBAL gives one answer */
    store_one(ns, 0, PMIX_LOCAL, "oc.gs", "L0");
    store_one(ns, 1, PMIX_GLOBAL, "oc.gs", "G1");
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_GLOBAL, false, false, NULL, NULL};
    report("a search of every rank at global scope gives one value",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.gs", &got, &n) && 1 == n);
    free(got);
    got = NULL;

    /* a search of every rank: the lowest rank answers, whichever table */
    store_one(ns, 3, PMIX_GLOBAL, "oc.low", "three");
    store_one(ns, 1, PMIX_REMOTE, "oc.low", "one");
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_SCOPE_UNDEF, false, true, NULL, NULL};
    report("a get from any rank takes the lowest rank across tables",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.low", &got, NULL) && NULL != got &&
               0 == strcmp(got, "one"));
    free(got);
    got = NULL;
    store_one(ns, 2, PMIX_LOCAL, "oc.low2", "two");
    store_one(ns, 1, PMIX_GLOBAL, "oc.low2", "one");
    report("...a lower rank in global beats a higher one in local",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.low2", &got, NULL) && NULL != got &&
               0 == strcmp(got, "one"));
    free(got);
    got = NULL;
    /* what a client has read about a rank sits in "internal"; reading it
     * first must not change which rank a later search answers with */
    store_one(ns, 3, PMIX_INTERNAL, "oc.low3", "three-cached");
    store_one(ns, 1, PMIX_LOCAL, "oc.low3", "one");
    report("...a lower rank's put beats a higher rank held in internal",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.low3", &got, NULL) && NULL != got &&
               0 == strcmp(got, "one"));
    free(got);
    got = NULL;
    store_one(ns, 1, PMIX_INTERNAL, "oc.low4", "one-cached");
    store_one(ns, 2, PMIX_REMOTE, "oc.low4", "two");
    report("...and a lower rank held in internal beats a higher rank's put",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.low4", &got, NULL) && NULL != got &&
               0 == strcmp(got, "one-cached"));
    free(got);
    got = NULL;

    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_LOCAL, true, false, NULL, NULL};
    report("an exact read needs a rank",
           PMIX_ERR_BAD_PARAM == oc_read(ns, &r, "oc.low", NULL, NULL));

    /* this process's own data: no copy outside the table for its scope,
     * and with no scope the PMIX_LOCAL value answers - a process is on its
     * own node. Say where it is, so a get sees it there. */
    store_one(me, myrank, PMIX_INTERNAL, PMIX_HOSTNAME, pmix_globals.hostname);
    store_one(me, myrank, PMIX_REMOTE, "oc.own", "own-r");
    store_one(me, myrank, PMIX_LOCAL, "oc.own", "own-l");
    store_one(me, myrank, PMIX_LOCAL, "oc.own2", "own2-l");
    store_one(me, myrank, PMIX_REMOTE, "oc.own2", "own2-r");
    store_one(me, myrank, PMIX_GLOBAL, "oc.ownG", "own-g");
    report("own data is not copied into internal",
           oc_is(me, myrank, PMIX_INTERNAL, false, NULL, "oc.own", NULL) &&
               oc_is(me, myrank, PMIX_INTERNAL, false, NULL, "oc.ownG", NULL));
    report("an own key read with no scope is its local value, put last",
           oc_is(me, myrank, PMIX_SCOPE_UNDEF, false, NULL, "oc.own", "own-l"));
    report("...and put first", oc_is(me, myrank, PMIX_SCOPE_UNDEF, false, NULL, "oc.own2",
                                     "own2-l"));
    report("...an own global key reads with no scope",
           oc_is(me, myrank, PMIX_SCOPE_UNDEF, false, NULL, "oc.ownG", "own-g"));
    r = (onecopy_read_t){myrank, PMIX_SCOPE_UNDEF, false, false, NULL, "oc.own"};
    (void) oc_read(me, &r, NULL, &got, &n);
    report("everything about me: a key put at both scopes appears twice", 2 == n);
    free(got);
    got = NULL;
    r.countkey = "oc.ownG";
    (void) oc_read(me, &r, NULL, NULL, &n);
    report("...a global key appears once", 1 == n);
    store_one(me, myrank, PMIX_INTERNAL, "oc.ownI", "own-i");
    store_one(me, myrank, PMIX_LOCAL, "oc.ownI", "own-il");
    r.countkey = "oc.ownI";
    (void) oc_read(me, &r, NULL, &got, &n);
    report("...a key put internal and local appears twice",
           2 == n);
    report("...and a keyed read with no scope gives the put value",
           oc_is(me, myrank, PMIX_SCOPE_UNDEF, false, NULL, "oc.ownI", "own-il") &&
               oc_is(me, myrank, PMIX_INTERNAL, false, NULL, "oc.ownI", "own-i"));
    free(got);
    got = NULL;

    /* A server never applies the rule to its own gets, so a fetch under the
     * rule in a server answers one of its clients - and to that reader the
     * server's own PMIX_REMOTE data is another process's, on this node. */
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_SCOPE_UNDEF, false, true, NULL, NULL};
    store_one(me, myrank, PMIX_REMOTE, "oc.ownR", "own-r-only");
    report("a server answering a client does not show it the server's remote data",
           PMIX_SUCCESS != oc_read(me, &r, "oc.ownR", &got, NULL) && NULL == got);
    free(got);
    got = NULL;

    /* A client's get of itself follows the rule: it is a peer on its own
     * node, so it sees its local and global data and not its remote-only
     * data - in a search of every rank too. */
    oc_client_view = true;
    report("a client's get of its own remote-only key from any rank does not find it",
           PMIX_SUCCESS != oc_read(me, &r, "oc.ownR", &got, NULL) && NULL == got);
    free(got);
    got = NULL;
    r = (onecopy_read_t){myrank, PMIX_SCOPE_UNDEF, false, true, NULL, NULL};
    report("...nor naming its own rank",
           PMIX_SUCCESS != oc_read(me, &r, "oc.ownR", &got, NULL) && NULL == got);
    free(got);
    got = NULL;
    report("...while a key it put at both scopes reads as its local value",
           PMIX_SUCCESS == oc_read(me, &r, "oc.own", &got, NULL) && NULL != got &&
               0 == strcmp(got, "own-l"));
    free(got);
    got = NULL;
    /* where it is does not depend on being told: with no hostname for
     * itself it is still on its own node, not on one we cannot tell */
    store_one(me, myrank, PMIX_DEL_INTERNAL, PMIX_HOSTNAME, NULL);
    report("...even with no hostname for itself",
           PMIX_SUCCESS == oc_read(me, &r, "oc.own", &got, NULL) && NULL != got &&
               0 == strcmp(got, "own-l"));
    free(got);
    got = NULL;
    store_one(me, myrank, PMIX_INTERNAL, PMIX_HOSTNAME, pmix_globals.hostname);
    /* a scope it names shows it its own data at that scope, so it can
     * check what it put */
    r.scope = PMIX_REMOTE;
    report("...and naming the remote scope shows it its remote value",
           PMIX_SUCCESS == oc_read(me, &r, "oc.ownR", &got, NULL) && NULL != got &&
               0 == strcmp(got, "own-r-only"));
    free(got);
    got = NULL;
    r.scope = PMIX_LOCAL;
    report("...and naming the local scope does not",
           PMIX_SUCCESS != oc_read(me, &r, "oc.ownR", &got, NULL) && NULL == got);
    free(got);
    got = NULL;
    /* everything about itself is everything it put */
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_SCOPE_UNDEF, false, true, NULL, "oc.ownR"};
    (void) oc_read(me, &r, NULL, NULL, &n);
    report("a client's read of every rank holds its own remote key once", 1 == n);
    r.countkey = "oc.ownI";
    (void) oc_read(me, &r, NULL, NULL, &n);
    report("...and a key it put internal and local twice", 2 == n);
    oc_client_view = false;

    /* A rank whose node we cannot tell, holding a key at both PMIX_LOCAL
     * and PMIX_REMOTE: which copy the reader may see depends on where the
     * rank is, so neither is given. */
    store_one(ns, 7, PMIX_LOCAL, "oc.dup", "dup-l");
    store_one(ns, 7, PMIX_REMOTE, "oc.dup", "dup-r");
    r = (onecopy_read_t){7, PMIX_SCOPE_UNDEF, false, true, NULL, NULL};
    report("a key at both scopes of a rank on no known node is a duplicate",
           PMIX_ERR_DUPLICATE_KEY == oc_read(ns, &r, "oc.dup", &got, NULL) && NULL == got);
    free(got);
    got = NULL;
    r.rank = PMIX_RANK_UNDEF;
    report("...in a search of every rank too",
           PMIX_ERR_DUPLICATE_KEY == oc_read(ns, &r, "oc.dup", &got, NULL) && NULL == got);
    free(got);
    got = NULL;
    r = (onecopy_read_t){7, PMIX_LOCAL, false, true, NULL, NULL};
    report("...but a scope saying where it is picks one",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.dup", &got, NULL) && NULL != got &&
               0 == strcmp(got, "dup-l"));
    free(got);
    got = NULL;

    /* Group info carries reserved keys (PMIX_GROUP_LOCAL_CID) and is
     * stored at PMIX_GLOBAL, so a reserved key is not only in internal */
    store_one(ns, 5, PMIX_GLOBAL, "pmix.test.rsvd", "rsvd-g");
    report("a reserved key stored at global reads with no scope",
           oc_is(ns, 5, PMIX_SCOPE_UNDEF, false, NULL, "pmix.test.rsvd", "rsvd-g"));
    store_one(ns, 5, PMIX_INTERNAL, "pmix.test.rsvd2", "rsvd2-i");
    store_one(ns, 5, PMIX_GLOBAL, "pmix.test.rsvd2", "rsvd2-g");
    report("...and one held in internal as well reads from internal",
           oc_is(ns, 5, PMIX_SCOPE_UNDEF, false, NULL, "pmix.test.rsvd2", "rsvd2-i"));

    /* A walk over a job's ranks visits the ranks held, however far apart:
     * one held far above the job's size is still found */
    store_one(ns, 1000000, PMIX_REMOTE, "oc.sparse", "far");
    r = (onecopy_read_t){PMIX_RANK_UNDEF, PMIX_SCOPE_UNDEF, false, false, NULL, "oc.sparse"};
    (void) oc_read(ns, &r, NULL, NULL, &n);
    report("a read of every rank includes a rank held far above the job's size", 1 == n);
    report("...and a search of every rank finds it",
           PMIX_SUCCESS == oc_read(ns, &r, "oc.sparse", &got, NULL) && NULL != got &&
               0 == strcmp(got, "far"));
    free(got);
    got = NULL;
}

/* ------------------------------------------------------------------ */
/* realm classifiers                                                    */
/* ------------------------------------------------------------------ */

/* pmix_check_node_info() and its two siblings decide which realm a key
 * belongs to when the caller gave no qualifier, and gds_fetch consults
 * them on every keyed fetch. They short-circuit on
 * PMIx_Check_reserved_key() before searching, which is only sound
 * while every key they list is "pmix"-prefixed.
 *
 * That is true today and there is nothing to keep it true: a
 * node-scoped attribute added to the standard without the prefix would
 * be silently dropped by the short-circuit and quietly land in the
 * wrong realm. Assert each listed key still classifies, so the day
 * that happens this fails rather than the key going missing. */
static void test_realm_classifiers(void)
{
    static const char *const nodekeys[] = {PMIX_HOSTNAME, PMIX_NODEID, PMIX_LOCAL_PEERS,
                                           PMIX_LOCAL_SIZE, PMIX_NODE_SIZE, PMIX_LOCALLDR,
                                           PMIX_AVAIL_PHYS_MEMORY, PMIX_FABRIC_DEVICES, NULL};
    static const char *const appkeys[] = {PMIX_APP_SIZE, PMIX_APPLDR, PMIX_APP_ARGV, PMIX_WDIR,
                                          PMIX_PSET_NAME, PMIX_PSET_MEMBERS, PMIX_APP_MAP_TYPE,
                                          PMIX_APP_MAP_REGEX, NULL};
    static const char *const sesskeys[] = {PMIX_SESSION_ID, PMIX_CLUSTER_ID, PMIX_UNIV_SIZE,
                                           PMIX_TMPDIR, PMIX_TDIR_RMCLEAN,
                                           PMIX_HOSTNAME_KEEP_FQDN, PMIX_RM_NAME,
                                           PMIX_RM_VERSION, NULL};
    size_t n;
    bool ok;

    for (n = 0, ok = true; NULL != nodekeys[n]; n++) {
        if (!pmix_check_node_info(nodekeys[n])) {
            fprintf(stdout, "    node key not classified: %s\n", nodekeys[n]);
            ok = false;
        }
    }
    report("realm: every listed node key classifies", ok);

    for (n = 0, ok = true; NULL != appkeys[n]; n++) {
        if (!pmix_check_app_info(appkeys[n])) {
            fprintf(stdout, "    app key not classified: %s\n", appkeys[n]);
            ok = false;
        }
    }
    report("realm: every listed app key classifies", ok);

    for (n = 0, ok = true; NULL != sesskeys[n]; n++) {
        if (!pmix_check_session_info(sesskeys[n])) {
            fprintf(stdout, "    session key not classified: %s\n", sesskeys[n]);
            ok = false;
        }
    }
    report("realm: every listed session key classifies", ok);

    /* the realms stay distinct - a node key is not an app key */
    report("realm: a node key is not app or session",
           !pmix_check_app_info(PMIX_HOSTNAME) && !pmix_check_session_info(PMIX_HOSTNAME));

    /* an ordinary application key belongs to none of them, which is the
     * case the reserved-key short-circuit is there to make cheap */
    report("realm: an application key belongs to no realm",
           !pmix_check_node_info("my.app.key") && !pmix_check_app_info("my.app.key")
               && !pmix_check_session_info("my.app.key"));

    /* NULL is legal on this path - a PMIx_Get with no key means "all
     * data for this proc" - and must not be searched for */
    report("realm: a NULL key belongs to no realm",
           !pmix_check_node_info(NULL) && !pmix_check_app_info(NULL)
               && !pmix_check_session_info(NULL) && !pmix_check_special_key(NULL));
}

/* ------------------------------------------------------------------ */
/* the shmem3 module's job segment                                      */
/* ------------------------------------------------------------------ */

/* Build a peer bound to a specific gds module, packable enough for
 * register_job_info() to write a reply into.
 *
 * The wire format and role are borrowed from the local server's own
 * peer: nothing here is a real client, but pack_shmem3_connection_info()
 * does call PMIX_BFROPS_PACK against this peer and reads peer->info, so
 * both have to be real. */
static pmix_peer_t *mkgdspeer(const char *nspace, pmix_rank_t nprocs,
                              pmix_gds_base_module_t *mod)
{
    pmix_peer_t *p;
    pmix_namespace_t *ns;

    p = PMIX_NEW(pmix_peer_t);
    ns = PMIX_NEW(pmix_namespace_t);
    ns->nspace = strdup(nspace);
    ns->nprocs = nprocs;
    memcpy(&ns->compat, &pmix_globals.mypeer->nptr->compat, sizeof(ns->compat));
    ns->compat.gds = mod;
    p->nptr = ns;
    p->info = PMIX_NEW(pmix_rank_info_t);
    p->info->pname.nspace = strdup(nspace);
    p->info->pname.rank = 0;
    p->info->peerid = 0;
    memcpy(&p->proc_type, &pmix_globals.mypeer->proc_type, sizeof(p->proc_type));
    return p;
}

/* How many times shmem3 said a job update changed nothing, in what the
 * gds framework wrote to "log" since it was last rewound. */
#define NOTHING_PUBLISHED "none of them changed - nothing published"

static int count_unchanged(FILE *log)
{
    char line[1024];
    int n = 0;

    fflush(stderr);
    rewind(log);
    while (NULL != fgets(line, sizeof(line), log)) {
        if (NULL != strstr(line, NOTHING_PUBLISHED)) {
            n++;
        }
    }
    return n;
}

/* A host restating a job's cpusets and topology unchanged publishes
 * nothing.
 *
 * A segment holds a cpuset or topology in flat form, and the update
 * compares each restated value with a copy taken back out of it. That
 * copy says "hwloc" for its source, while the topology a host has from
 * PMIx_Load_topology says "hwloc:<version>", one a host built may name
 * no source at all, and an unbound process's cpuset has no bitmap to
 * print. Each made a restatement count as a change, and a published
 * segment is never taken back.
 *
 * What shmem3 publishes is not visible from here, so this reads its
 * verbose output: an update that changes nothing says so. */
#define RESTATED 8
static void test_shmem3_restatement(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir, info[RESTATED];
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_cpuset_t bound, unbound, unsourced;
    pmix_nspace_t ns;
    pmix_status_t rc;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    uint32_t nprocs = 1;
    char *nodemap, *procmap;
    FILE *log;
    int errfd, before;  // updates that published nothing, after the first

    fprintf(stdout, "\n-- shmem3 restatement --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }
    rc = PMIx_Load_topology(&topo);
    if (PMIX_SUCCESS != rc || NULL == topo.topology) {
        fprintf(stdout, "    SKIP  no local topology\n");
        return;
    }

    /* the values are the caller's, carried by pointer, as a host hands
     * them over: the topology keeps the source PMIx_Load_topology gave it */
    PMIX_CPUSET_CONSTRUCT(&bound);
    PMIx_Parse_cpuset_string("hwloc:0-3", &bound);
    PMIX_CPUSET_CONSTRUCT(&unbound);
    unbound.source = strdup("hwloc");
    /* and one that names no source, which makes it hwloc's */
    PMIX_CPUSET_CONSTRUCT(&unsourced);
    PMIx_Parse_cpuset_string("hwloc:1,3", &unsourced);
    free(unsourced.source);
    unsourced.source = NULL;
    for (int n = 0; n < RESTATED; n++) {
        PMIX_INFO_CONSTRUCT(&info[n]);
    }
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_LOAD_KEY(info[1].key, "gds.test.restate.bound");
    info[1].value.type = PMIX_PROC_CPUSET;
    info[1].value.data.cpuset = &bound;
    PMIX_LOAD_KEY(info[2].key, "gds.test.restate.unbound");
    info[2].value.type = PMIX_PROC_CPUSET;
    info[2].value.data.cpuset = &unbound;
    PMIX_LOAD_KEY(info[3].key, PMIX_TOPOLOGY2);
    info[3].value.type = PMIX_TOPO;
    info[3].value.data.topo = &topo;
    PMIX_LOAD_KEY(info[4].key, "gds.test.restate.unsourced");
    info[4].value.type = PMIX_PROC_CPUSET;
    info[4].value.data.cpuset = &unsourced;
    /* a pointer, an array of them, and one inside an array of infos: a
     * segment holds each without the pointer */
    PMIX_LOAD_KEY(info[5].key, "gds.test.restate.ptr");
    info[5].value.type = PMIX_POINTER;
    info[5].value.data.ptr = &topo;
    PMIX_LOAD_KEY(info[6].key, "gds.test.restate.ptrs");
    info[6].value.type = PMIX_DATA_ARRAY;
    info[6].value.data.darray = PMIx_Data_array_create(2, PMIX_POINTER);
    ((void **) info[6].value.data.darray->array)[0] = &topo;
    ((void **) info[6].value.data.darray->array)[1] = &bound;
    PMIX_LOAD_KEY(info[7].key, "gds.test.restate.nested");
    info[7].value.type = PMIX_DATA_ARRAY;
    info[7].value.data.darray = PMIx_Data_array_create(2, PMIX_INFO);
    {
        pmix_info_t *in = (pmix_info_t *) info[7].value.data.darray->array;

        PMIX_INFO_LOAD(&in[0], "gds.test.restate.count", &nprocs, PMIX_UINT32);
        PMIX_LOAD_KEY(in[1].key, "gds.test.restate.inner");
        in[1].value.type = PMIX_POINTER;
        in[1].value.data.ptr = &topo;
    }

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0");
    {
        pmix_info_t reg[RESTATED + 2];

        memcpy(reg, info, sizeof(info));
        PMIX_INFO_LOAD(&reg[RESTATED], PMIX_NODE_MAP, nodemap, PMIX_STRING);
        PMIX_INFO_LOAD(&reg[RESTATED + 1], PMIX_PROC_MAP, procmap, PMIX_STRING);
        PMIX_LOAD_NSPACE(ns, "gds-restate");
        rc = PMIx_server_register_nspace(ns, nprocs, reg, RESTATED + 2, NULL, NULL);
        PMIX_INFO_DESTRUCT(&reg[RESTATED]);
        PMIX_INFO_DESTRUCT(&reg[RESTATED + 1]);
    }
    free(nodemap);
    free(procmap);
    report("a job carrying cpusets and a topology registers", registered(rc));
    if (!registered(rc)) {
        goto out;
    }
    peer = mkgdspeer("gds-restate", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("its job segment builds", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(peer);
        goto out;
    }

    /* the framework's output stream is closed at verbosity 0 */
    log = tmpfile();
    errfd = (NULL == log) ? -1 : dup(STDERR_FILENO);
    if (0 > errfd || 0 > dup2(fileno(log), STDERR_FILENO)) {
        fprintf(stdout, "    SKIP  cannot capture the gds output\n");
        if (NULL != log) {
            fclose(log);
        }
        PMIX_RELEASE(peer);
        goto dereg;
    }
    pmix_gds_base_framework.framework_output = pmix_output_open(NULL);
    pmix_output_set_verbosity(pmix_gds_base_framework.framework_output, 2);

    rc = PMIx_server_register_nspace(ns, -1, info, RESTATED, NULL, NULL);
    before = count_unchanged(log);
    fseek(log, 0, SEEK_END);

    /* and one that does change something */
    PMIX_CPUSET_DESTRUCT(&bound);
    PMIX_CPUSET_CONSTRUCT(&bound);
    PMIx_Parse_cpuset_string("hwloc:4-7", &bound);
    PMIx_server_register_nspace(ns, -1, info, RESTATED, NULL, NULL);
    fseek(log, 0, SEEK_END);
    /* and a value that shares its array with a pointer */
    ((pmix_info_t *) info[7].value.data.darray->array)[0].value.data.uint32 = 99;
    PMIx_server_register_nspace(ns, -1, info, RESTATED, NULL, NULL);
    fseek(log, 0, SEEK_END);

    pmix_output_close(pmix_gds_base_framework.framework_output);
    pmix_gds_base_framework.framework_output = -1;
    fflush(stderr);
    dup2(errfd, STDERR_FILENO);
    close(errfd);

    report("restating unchanged cpusets - one with no source - a topology and pointers publishes nothing",
           registered(rc) && 1 == before);
    report("restating a changed cpuset, then a changed value beside a pointer, publishes each",
           before == count_unchanged(log));
    fclose(log);
    PMIX_RELEASE(peer);

dereg:
    PMIx_server_deregister_nspace(ns, NULL, NULL);
out:
    PMIX_INFO_DESTRUCT(&info[6]);
    PMIX_INFO_DESTRUCT(&info[7]);
    PMIX_CPUSET_DESTRUCT(&bound);
    PMIX_CPUSET_DESTRUCT(&unbound);
    PMIX_CPUSET_DESTRUCT(&unsourced);
    PMIx_Topology_destruct(&topo);
}

/* Drive the shmem3 module end to end: register a job, have it build its
 * shared segments, then read them back through its own fetch.
 *
 * shmem3 is not built on macOS at all and disqualifies itself where
 * /proc/self/maps is absent, so this reports a skip rather than a
 * failure when it is not the module that answers. That is the whole
 * reason contrib/dockerswarm/run-gds-tests.sh exists - but the parts
 * that a single process CAN reach are worth reaching from make check,
 * because on Linux this is the only place they run without a DVM.
 *
 * The job info deliberately carries three shapes a host is entitled to
 * send and this component used to take on trust:
 *
 *   - a job-level PMIX_DATA_ARRAY whose elements are NOT pmix_info_t.
 *     The segment sizing pass read element zero of every data array as
 *     one, so PMIX_CHECK_KEY walked up to PMIX_MAX_KEYLEN bytes past an
 *     eight-byte allocation.
 *   - PMIX_USERID as a value that is neither a number nor a name (a byte
 *     object). The job's uid says whose copy of a session the job reads;
 *     add_nspace once took it from the union directly, so the low half of
 *     a pointer became it. The component now takes the job's owner from
 *     registration (get_one_id in src/server/pmix_server_access.c, which
 *     refuses this shape - and resolves a string, a user name, or refuses
 *     it if it names nobody), so this case checks only that the shape
 *     reaches the component harmlessly.
 *   - a session array, so the session segment is built too.
 */
static void test_shmem3_job_segment(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, *iptr, dir;
    pmix_data_array_t *array;
    pmix_nspace_t ns;
    pmix_status_t rc;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_cb_t cb;
    pmix_proc_t proc;
    uint32_t nprocs = 2, sid = 11, univ = 4;
    /* Bytes, not infos - and chosen so that reading element zero as a
     * pmix_info_t finds a key that MATCHES. PMIx_Check_key() stops at the
     * first differing byte, so an array of arbitrary bytes is read one
     * byte past its start and no further; it takes a leading string that
     * really is the key to carry the read on into info[0].value, which
     * sits 512 bytes into a 16-byte allocation. */
    char impostor[16] = PMIX_SESSION_ID;
    char *nodemap, *procmap;

    fprintf(stdout, "\n-- shmem3 job segment --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0-1");

    PMIX_INFO_CREATE(info, 7);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    /* PMIX_USERID with a value that is not a uid */
    {
        pmix_byte_object_t notuid = {.bytes = (char *) "not-a-uid", .size = 9};
        PMIX_INFO_LOAD(&info[4], PMIX_USERID, &notuid, PMIX_BYTE_OBJECT);
    }
    /* a data array of bytes, not of infos */
    PMIX_DATA_ARRAY_CREATE(array, sizeof(impostor), PMIX_BYTE);
    memcpy(array->array, impostor, sizeof(impostor));
    PMIX_LOAD_KEY(info[5].key, "gds.test.bytes");
    info[5].value.type = PMIX_DATA_ARRAY;
    info[5].value.data.darray = array;
    /* a session array, so the session segment is built as well */
    PMIX_INFO_CREATE(iptr, 1);
    PMIX_INFO_LOAD(&iptr[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(array, 1, PMIX_INFO);
    memcpy(array->array, iptr, sizeof(pmix_info_t));
    free(iptr);
    PMIX_LOAD_KEY(info[6].key, PMIX_SESSION_INFO_ARRAY);
    info[6].value.type = PMIX_DATA_ARRAY;
    info[6].value.data.darray = array;

    PMIX_LOAD_NSPACE(ns, "gds-shmem3-job");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 7, NULL, NULL);
    report("a job carrying a non-info data array registers", registered(rc));
    if (!registered(rc)) {
        fprintf(stdout, "        (register_nspace: %s)\n", PMIx_Error_string(rc));
    }
    PMIX_INFO_FREE(info, 7);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        return;
    }

    /* Building the segments happens here, on the first peer to ask. */
    peer = mkgdspeer("gds-shmem3-job", nprocs, mod);
    /* heap, not stack - see the note on register_session_job() */
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    report("shmem3 registers job info and describes its segments",
           PMIX_SUCCESS == rc && 0 < reply->bytes_used);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (register_job_info: %s)\n",
                PMIx_Error_string(rc));
    }
    PMIX_RELEASE(reply);

    /* Read a plain job-level key back out of the segment we just built,
     * through shmem3's own fetch. */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-shmem3-job", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    /* PMIX_JOB_SIZE and not, say, PMIX_UNIV_SIZE: the datastore stores
     * the latter under its replacement's name, so asking for it here
     * would be testing the deprecation mapping rather than the segment. */
    cb.key = PMIX_JOB_SIZE;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("a job-level key reads back out of the shared segment",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
    if (PMIX_SUCCESS != rc || 1 != pmix_list_get_size(&cb.kvs)) {
        fprintf(stdout, "        (fetch: %s, %zu values)\n",
                PMIx_Error_string(rc), pmix_list_get_size(&cb.kvs));
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* The whole-job form, which walks the node, app and session lists
     * and rebuilds a proc array per rank. */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-shmem3-job", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("the whole-job fetch returns the segment's contents",
           PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* A key nobody stored is a miss, not a fault. */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-shmem3-job", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = "gds.test.absent";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("an absent key misses rather than faults", PMIX_SUCCESS != rc);
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* Deregistering has to give the segments back - the tracker owns
     * their mappings, and the arena reservation goes with it. */
    PMIX_GDS_DEL_NSPACE(rc, "gds-shmem3-job");
    report("deregistering the nspace releases the segments",
           PMIX_SUCCESS == rc);

    PMIX_RELEASE(peer);
}

/* How many times does needle occur in the packed bytes of b? */
static size_t buffer_count(pmix_buffer_t *b, const char *needle)
{
    const size_t nlen = strlen(needle);
    size_t n = 0;

    if (NULL == b->base_ptr || b->bytes_used < nlen) {
        return 0;
    }
    for (size_t i = 0; i + nlen <= b->bytes_used; i++) {
        if (0 == memcmp(&b->base_ptr[i], needle, nlen)) {
            n++;
        }
    }
    return n;
}

/* Job data at init that describes no segment - what the server packs once
 * the namespace has switched to hash after this client was told shmem3 -
 * is answered PMIX_ERR_TAKE_NEXT_OPTION, so the client reports hash rather
 * than coming up with nothing stored. */
static void test_shmem3_job_data_without_segments(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir;
    pmix_buffer_t *buf;
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_status_t rc;
    uint32_t nprocs = 2;

    fprintf(stdout, "\n-- shmem3 job data in another module's format --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    buf = PMIX_NEW(pmix_buffer_t);
    val.type = PMIX_UINT32;
    val.data.uint32 = nprocs;
    kv.key = (char *) PMIX_JOB_SIZE;
    kv.value = &val;
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &kv, 1, PMIX_KVAL);
    if (PMIX_SUCCESS == rc) {
        rc = mod->store_job_info("gds-shmem3-nosegs", buf);
    }
    report("job data at init that describes no segment is answered TAKE_NEXT_OPTION",
           PMIX_ERR_TAKE_NEXT_OPTION == rc);
    if (PMIX_ERR_TAKE_NEXT_OPTION != rc) {
        fprintf(stdout, "        (store_job_info: %s)\n", PMIx_Error_string(rc));
    }
    PMIX_RELEASE(buf);
}

static size_t count_segments(const char *nspace, const char *kind);

/* A cached job-info reply that is dropped must be described again, not
 * rebuilt.
 *
 * shmem3 drops its cached reply whenever what a client attaching now
 * must be told changes - a fence that publishes a local generation, a
 * deleted key, a session or job update - and builds a fresh one for the
 * next client that connects. It used to rebuild the job data along
 * with it: a second registration segment, always named "jobdata", so it
 * collided with the first. The create removed the live file as a
 * leftover and put the second one at that path, and the reply described
 * both segments under the one name. A client mapped the first's address
 * and size over the second's contents and died on its first fetch - the
 * run_tests18.pl failure, which needs a client of a namespace to
 * connect after that namespace's first fence.
 *
 * The deleted key is what drops the reply here, because it is the one
 * of those paths a single process can drive. The second reply has to
 * name the job segment exactly once. */
static void test_shmem3_reply_refresh_keeps_job_segment(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_status_t rc;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_proc_t proc;
    pmix_cb_t cb;
    uint32_t nprocs = 2;
    char *nodemap, *procmap;
    const char *segname = "gds-shmem3-rereg.jobdata";
    size_t first = 0, second = 0;

    fprintf(stdout, "\n-- shmem3 reply refresh --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0-1");
    PMIX_INFO_CREATE(info, 4);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    {
        uint32_t one = 1;
        PMIX_INFO_LOAD(&info[3], "gds.test.withdrawn", &one, PMIX_UINT32);
    }
    PMIX_LOAD_NSPACE(ns, "gds-shmem3-rereg");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 4, NULL, NULL);
    PMIX_INFO_FREE(info, 4);
    free(nodemap);
    free(procmap);
    report("refresh: the job registers", registered(rc));
    if (!registered(rc)) {
        return;
    }

    /* the first client to connect builds the segments */
    peer = mkgdspeer("gds-shmem3-rereg", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    if (PMIX_SUCCESS == rc) {
        first = buffer_count(reply, segname);
    }
    PMIX_RELEASE(reply);
    report("refresh: the first reply names the job segment once",
           PMIX_SUCCESS == rc && 1 == first);

    /* Replies waiting to be sent share the segment's one descriptor:
     * fifty of them held at once leave the server with one on it */
    {
        pmix_buffer_t *held[50];
        size_t nheld = 0, nfds;
        int i;

        for (i = 0; i < 50; i++) {
            held[i] = PMIX_NEW(pmix_buffer_t);
            PMIX_GDS_REGISTER_JOB_INFO(rc, peer, held[i]);
            if (PMIX_SUCCESS == rc && 0 < held[i]->nfds) {
                ++nheld;
            }
        }
        nfds = count_segments("gds-shmem3-rereg", "jobdata");
        if (SIZE_MAX == nfds) {
            fprintf(stdout, "    SKIP  replies share a descriptor (no /proc/self/fd)\n");
        } else {
            report("refresh: fifty replies waiting to be sent hold one descriptor between them",
                   50 == nheld && 1 == nfds);
            if (50 != nheld || 1 != nfds) {
                fprintf(stdout, "        (%zu replies carry descriptors, %zu held)\n", nheld,
                        nfds);
            }
        }
        for (i = 0; i < 50; i++) {
            PMIX_RELEASE(held[i]);
        }
    }

    /* something a later client must be told about: a job-level key the
     * job segment holds, withdrawn as a host withdraws one - at
     * PMIX_RANK_WILDCARD. That drops the reply. */
    PMIX_LOAD_PROCID(&proc, "gds-shmem3-rereg", PMIX_RANK_WILDCARD);
    PMIX_GDS_DEL_KEY(rc, peer->nptr, &proc, "gds.test.withdrawn");
    report("refresh: a key is withdrawn", PMIX_SUCCESS == rc);

    /* the next client to connect gets a fresh reply, which tells it */
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    if (PMIX_SUCCESS == rc) {
        second = buffer_count(reply, segname);
    }
    report("refresh: ...and the next reply records the withdrawal",
           PMIX_SUCCESS == rc && 1 == buffer_count(reply, "PMIX_GDS_SHMEM3_TOMBSTONE"));
    PMIX_RELEASE(reply);

    /* This job has no modex. A client that has yet to map a modex
     * generation records every notice, held key or not: the first one it
     * maps would carry the number such a record is dated with. */
    {
        const uint32_t role = pmix_globals.mypeer->proc_type.type;
        pmix_proc_t r0;
        size_t nrec = 0;

        pmix_globals.mypeer->proc_type.type = PMIX_PROC_CLIENT;
        PMIX_LOAD_PROCID(&r0, "gds-shmem3-rereg", 0);
        PMIX_GDS_DEL_KEY(rc, peer->nptr, &r0, "gds.test.unheld");
        pmix_globals.mypeer->proc_type.type = role;
        reply = PMIX_NEW(pmix_buffer_t);
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
            nrec = buffer_count(reply, "PMIX_GDS_SHMEM3_TOMBSTONE");
        }
        PMIX_RELEASE(reply);
        report("refresh: a client with no modex generation records a key nothing holds",
               PMIX_SUCCESS == rc && 2 == nrec);
    }
    report("refresh: the next reply still names the job segment once",
           PMIX_SUCCESS == rc && 1 == second);
    if (1 != second) {
        fprintf(stdout, "        (register_job_info: %s, named %zu times)\n",
                PMIx_Error_string(rc), second);
    }

    /* and what it describes still answers */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-shmem3-rereg", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = PMIX_JOB_SIZE;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("refresh: a job-level key still reads back",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    PMIX_GDS_DEL_NSPACE(rc, "gds-shmem3-rereg");
    PMIX_RELEASE(peer);
}

/* Does haystack contain needle? The register_job_info reply is packed
 * kvals, and what this test needs from it is only whether a particular
 * namespace name appears in it - which is a plain byte search, and keeps
 * the test out of the component's private blob format. */
static bool buffer_mentions(pmix_buffer_t *b, const char *needle)
{
    const size_t nlen = strlen(needle);

    if (NULL == b->base_ptr || b->bytes_used < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= b->bytes_used; i++) {
        if (0 == memcmp(&b->base_ptr[i], needle, nlen)) {
            return true;
        }
    }
    return false;
}

/* Register a job in a named session and build its segments. Returns the
 * peer, with the register_job_info reply in *reply for the caller. */
/* NOTE the heap reply. pmix_server_switchyard.c passes PMIX_NEW(pmix_buffer_t)
 * here, and it has to: gds/hash may PMIX_RETAIN the reply into ns->jobbkt so
 * it can hand the same packed job description to the job's other local
 * clients. A stack buffer passed here is retained, destructed by the caller,
 * and then released again when the namespace is torn down - which asserts on
 * the object magic in a debug build and is silent corruption in an optimized
 * one. Do not "simplify" this back to a stack buffer. */
/* With owner non-NULL, the job's two clients are registered as owner[0]
 * (uid) and owner[1] (gid), naming its owner, before its segments are
 * built */
static pmix_peer_t *register_owned_session_job(const char *nsname, uint32_t sid,
                                               pmix_gds_base_module_t *mod,
                                               const uint32_t *owner, bool host_names,
                                               pmix_buffer_t **reply,
                                               pmix_status_t *rc);

static pmix_peer_t *register_session_job(const char *nsname, uint32_t sid,
                                         pmix_gds_base_module_t *mod,
                                         pmix_buffer_t **reply,
                                         pmix_status_t *rc)
{
    return register_owned_session_job(nsname, sid, mod, NULL, false, reply, rc);
}

static pmix_peer_t *register_owned_session_job(const char *nsname, uint32_t sid,
                                               pmix_gds_base_module_t *mod,
                                               const uint32_t *owner, bool host_names,
                                               pmix_buffer_t **reply,
                                               pmix_status_t *rc)
{
    pmix_proc_t cproc;
    pmix_rank_t r;
    pmix_info_t *info, *iptr;
    pmix_data_array_t *array;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    uint32_t nprocs = 2;
    char *nodemap = strdup(pmix_globals.hostname);
    char *procmap = strdup("0-1");
    size_t ninfo = (NULL != owner && host_names) ? 6 : 4;

    PMIX_INFO_CREATE(info, ninfo);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_INFO_CREATE(iptr, 1);
    PMIX_INFO_LOAD(&iptr[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(array, 1, PMIX_INFO);
    memcpy(array->array, iptr, sizeof(pmix_info_t));
    free(iptr);
    PMIX_LOAD_KEY(info[3].key, PMIX_SESSION_INFO_ARRAY);
    info[3].value.type = PMIX_DATA_ARRAY;
    info[3].value.data.darray = array;
    if (6 == ninfo) {
        /* the host names the job's owner */
        PMIX_INFO_LOAD(&info[4], PMIX_USERID, &owner[0], PMIX_UINT32);
        PMIX_INFO_LOAD(&info[5], PMIX_GRPID, &owner[1], PMIX_UINT32);
    }

    PMIX_LOAD_NSPACE(ns, nsname);
    *rc = PMIx_server_register_nspace(ns, nprocs, info, ninfo, NULL, NULL);
    PMIX_INFO_FREE(info, ninfo);
    free(nodemap);
    free(procmap);
    if (!registered(*rc)) {
        return NULL;
    }
    for (r = 0; NULL != owner && r < nprocs; r++) {
        PMIX_LOAD_PROCID(&cproc, nsname, r);
        *rc = PMIx_server_register_client(&cproc, (uid_t) owner[0], (gid_t) owner[1], NULL,
                                          NULL, NULL);
        if (!registered(*rc)) {
            return NULL;
        }
    }

    peer = mkgdspeer(nsname, nprocs, mod);
    *reply = PMIX_NEW(pmix_buffer_t);
    if (NULL == *reply) {
        *rc = PMIX_ERR_NOMEM;
        PMIX_RELEASE(peer);
        return NULL;
    }
    PMIX_GDS_REGISTER_JOB_INFO(*rc, peer, *reply);
    return peer;
}

/* Two jobs in one session share one session segment.
 *
 * This is what pmix_mca_gds_shmem3_component.sessions exists for, and it
 * did not happen before: each job built a private session object and its
 * own segment, so N jobs in a session cost N copies of the same session
 * data. A persistent DVM running many jobs under one allocation is the
 * case that makes that matter.
 *
 * The observable is the backing path the server hands each job's clients.
 * A session segment's path is built from the namespace of the job that
 * created it, so the second job's reply naming the FIRST job's namespace
 * can only mean it is describing the segment that job built. */
static void test_shmem3_shared_session(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir;
    pmix_peer_t *peer_a, *peer_b;
    pmix_buffer_t *reply_a, *reply_b;
    pmix_status_t rc_a, rc_b, rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    const uint32_t sid = 77;

    fprintf(stdout, "\n-- shmem3 shared session --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    peer_a = register_session_job("gds-sesh-a", sid, mod, &reply_a, &rc_a);
    if (NULL == peer_a || PMIX_SUCCESS != rc_a) {
        report("the first job in a session registers", false);
        if (NULL != peer_a) {
            PMIX_RELEASE(reply_a);
            PMIX_RELEASE(peer_a);
        }
        return;
    }
    report("the first job in a session registers", true);

    peer_b = register_session_job("gds-sesh-b", sid, mod, &reply_b, &rc_b);
    if (NULL == peer_b || PMIX_SUCCESS != rc_b) {
        report("the second job in the same session registers", false);
        PMIX_RELEASE(reply_a);
        PMIX_RELEASE(peer_a);
        if (NULL != peer_b) {
            PMIX_RELEASE(reply_b);
            PMIX_RELEASE(peer_b);
        }
        return;
    }
    report("the second job in the same session registers", true);

    /* The point of the case. */
    report("the second job is given the first job's session segment",
           buffer_mentions(reply_b, "gds-sesh-a"));
    /* ...and the converse, so a pass cannot come from the two replies
     * simply naming everything. */
    report("the first job is not given the second job's segments",
           !buffer_mentions(reply_a, "gds-sesh-b"));

    PMIX_RELEASE(reply_a);
    PMIX_RELEASE(reply_b);

    /* Dropping the job that built the segment must not take it away from
     * the one still in the session: the segment belongs to the session
     * object, which job B still holds a reference on. Before the segment
     * moved out of job_destruct(), this unmapped it under B. */
    PMIX_GDS_DEL_NSPACE(rc, "gds-sesh-a");
    report("deregistering the first job leaves the session standing",
           PMIX_SUCCESS == rc);

    /* The whole-job form specifically, and not a job-level key: only this
     * one walks the session list, which lives in the shared segment. A
     * keyed job-level fetch is answered out of job B's own segment and
     * would pass whether or not the session mapping survived. */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesh-b", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer_b, &cb);
    report("the surviving job still reads the shared session segment",
           PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* And the last job out gives the session segment back. */
    PMIX_GDS_DEL_NSPACE(rc, "gds-sesh-b");
    report("deregistering the last job releases the session segment",
           PMIX_SUCCESS == rc);

    PMIX_RELEASE(peer_a);
    PMIX_RELEASE(peer_b);
}

/* A session's copy is shared by the jobs of one user: the owner the host
 * named, or else the user the job's clients were registered as. Jobs of
 * two users in one session are each given a copy of their own, a third
 * job of the first user shares the first's, and a fourth, whose owner the
 * host names as the second user, shares the second's.
 *
 * The observable is the one test_shmem3_shared_session uses: a session
 * segment's path names the job that built it. */
static void test_shmem3_session_owner(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir;
    pmix_peer_t *pa, *pb, *pc, *pd;
    pmix_buffer_t *ra = NULL, *rb = NULL, *rcb = NULL, *rd = NULL;
    pmix_status_t rc;
    const uint32_t sid = 78;
    const uint32_t first[2] = {7100, 7101}, second[2] = {7200, 7201};
    pmix_namespace_t *ns;
    bool ok;

    fprintf(stdout, "\n-- shmem3 session copy by owner --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    pa = register_owned_session_job("gds-own-a", sid, mod, first, false, &ra, &rc);
    ok = (NULL != pa && PMIX_SUCCESS == rc);
    pb = ok ? register_owned_session_job("gds-own-b", sid, mod, second, false, &rb, &rc) : NULL;
    ok = ok && NULL != pb && PMIX_SUCCESS == rc;
    pc = ok ? register_owned_session_job("gds-own-c", sid, mod, first, false, &rcb, &rc) : NULL;
    ok = ok && NULL != pc && PMIX_SUCCESS == rc;
    pd = ok ? register_owned_session_job("gds-own-d", sid, mod, second, true, &rd, &rc) : NULL;
    ok = ok && NULL != pd && PMIX_SUCCESS == rc;
    report("four jobs of two users in one session register", ok);
    if (ok) {
        /* the server's record, not the peer's own namespace object
         * (mkgdspeer makes one of its own) */
        PMIX_LIST_FOREACH (ns, &pmix_globals.nspaces, pmix_namespace_t) {
            if (0 == strcmp(ns->nspace, "gds-own-a")) {
                break;
            }
        }
        if (&ns->super == pmix_list_get_end(&pmix_globals.nspaces)) {
            ns = NULL;
        }
        report("the job's owner is its clients' user",
               NULL != ns && PMIX_OWNER_FROM_CLIENT == ns->access.source &&
               first[0] == ns->access.uid);
        report("a job of another user is not given the first job's session segment",
               !buffer_mentions(rb, "gds-own-a"));
        report("...but a session segment of its own",
               buffer_mentions(rb, "gds-own-b"));
        report("a job of the first job's user is given its session segment",
               buffer_mentions(rcb, "gds-own-a"));
        report("a job the host names the second user owner of is given the second's",
               buffer_mentions(rd, "gds-own-b") && !buffer_mentions(rd, "gds-own-a"));
    }

    if (NULL != ra) {
        PMIX_RELEASE(ra);
    }
    if (NULL != rb) {
        PMIX_RELEASE(rb);
    }
    if (NULL != rcb) {
        PMIX_RELEASE(rcb);
    }
    if (NULL != rd) {
        PMIX_RELEASE(rd);
    }
    PMIX_GDS_DEL_NSPACE(rc, "gds-own-a");
    PMIX_GDS_DEL_NSPACE(rc, "gds-own-b");
    PMIX_GDS_DEL_NSPACE(rc, "gds-own-c");
    if (NULL != pa) {
        PMIX_RELEASE(pa);
    }
    if (NULL != pb) {
        PMIX_RELEASE(pb);
    }
    if (NULL != pc) {
        PMIX_RELEASE(pc);
    }
    PMIX_GDS_DEL_NSPACE(rc, "gds-own-d");
    if (NULL != pd) {
        PMIX_RELEASE(pd);
    }
}

/* Sessions are registered and deregistered, not inferred.
 *
 * The asymmetry this closes: nspaces have always been established and
 * torn down explicitly, while a session existed only as a side effect of
 * a PMIX_SESSION_INFO_ARRAY riding inside some job's registration. That
 * gave a session no way to be described before its first job, and no way
 * to survive its last - and a session with no jobs running in it is an
 * ordinary state, not an ended one, so the library must not infer the
 * end from the last job leaving. Only the host can say.
 */
static void test_session_registration(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t sinfo[2];
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    uint32_t univ = 8, maxprocs = 16;
    const uint32_t sid = 4242;

    fprintf(stdout, "\n-- session registration --\n");

    /* whichever component is active here - hash everywhere, shmem3 where
     * it builds - so this case covers both implementations */
    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    /* A session can be described before any job exists in it. */
    PMIX_INFO_LOAD(&sinfo[0], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    PMIX_INFO_LOAD(&sinfo[1], PMIX_MAX_PROCS, &maxprocs, PMIX_UINT32);
    rc = PMIx_server_register_session(sid, sinfo, 2, NULL, NULL);
    report("a session registers with no job in it", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (register_session: %s)\n", PMIx_Error_string(rc));
    }

    /* UINT32_MAX is the library's own spelling of "no session named", so
     * it cannot also be a session id. */
    rc = PMIx_server_register_session(UINT32_MAX, sinfo, 2, NULL, NULL);
    report("UINT32_MAX is refused as a session id", PMIX_ERR_BAD_PARAM == rc);

    /* Re-registering is not an error and does not disturb what is held:
     * a session's description belongs to the session, and by now it may
     * already have been handed to clients. */
    rc = PMIx_server_register_session(sid, sinfo, 2, NULL, NULL);
    report("re-registering a known session succeeds", PMIX_SUCCESS == rc);

    /* Now launch a job into it, the ordinary way. */
    peer = register_session_job("gds-sesreg-a", sid, mod, &reply, &rc);
    if (NULL == peer || PMIX_SUCCESS != rc) {
        report("a job launches into a registered session", false);
        if (NULL != peer) {
            PMIX_RELEASE(reply);
            PMIX_RELEASE(peer);
        }
        PMIX_INFO_DESTRUCT(&sinfo[0]);
        PMIX_INFO_DESTRUCT(&sinfo[1]);
        return;
    }
    report("a job launches into a registered session", true);
    PMIX_RELEASE(reply);

    /* The host's description reaches a client of that job. The whole-job
     * fetch is what walks the session's data. */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesreg-a", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("the session's registered data reaches the job",
           PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* The point of the whole exercise: the last job leaving does NOT end
     * the session. Another job may be about to be launched into it. */
    PMIX_GDS_DEL_NSPACE(rc, "gds-sesreg-a");
    report("deregistering the only job succeeds", PMIX_SUCCESS == rc);
    PMIX_RELEASE(peer);

    /* So a job launched afterwards still finds the session, and still
     * gets its data - without the host having to describe it again. */
    peer = register_session_job("gds-sesreg-b", sid, mod, &reply, &rc);
    if (NULL == peer || PMIX_SUCCESS != rc) {
        report("a later job still finds the session", false);
        if (NULL != peer) {
            PMIX_RELEASE(reply);
            PMIX_RELEASE(peer);
        }
        PMIX_INFO_DESTRUCT(&sinfo[0]);
        PMIX_INFO_DESTRUCT(&sinfo[1]);
        return;
    }
    PMIX_RELEASE(reply);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesreg-b", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("a job launched after the session emptied still reads it",
           PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* And the host ends it explicitly. */
    PMIx_server_deregister_session(sid, NULL, NULL);
    report("the host deregisters the session", true);

    /* Deregistering a session this server never had is not an error - a
     * host issues the call on every daemon. */
    PMIx_server_deregister_session(99999, NULL, NULL);
    report("deregistering an unknown session is not an error", true);

    PMIX_GDS_DEL_NSPACE(rc, "gds-sesreg-b");
    PMIX_RELEASE(peer);

    /* A session registered after being deregistered is a new one, and
     * takes a fresh description. */
    rc = PMIx_server_register_session(sid, sinfo, 2, NULL, NULL);
    report("the session id can be reused after deregistration",
           PMIX_SUCCESS == rc);
    PMIx_server_deregister_session(sid, NULL, NULL);

    PMIX_INFO_DESTRUCT(&sinfo[0]);
    PMIX_INFO_DESTRUCT(&sinfo[1]);
}

/* A blocking PMIx_server_register_session made from the progress thread.
 *
 * A host's up-call runs there, so this is the ordinary way to reach it,
 * and the call cannot wait for an event posted to the loop it is standing
 * in: it queues the registration and returns PMIX_SUCCESS. A blocking
 * call's inputs are the caller's again the moment it returns, though -
 * and the queued request used to keep a pointer to the caller's info
 * array, read only when the event ran. A caller that reused or released
 * its array in between had the session registered from whatever the
 * memory then held. The request takes a copy now.
 *
 * The caller's array is overwritten before the queued event can run (we
 * are still on the progress thread), so the session reading back the
 * ORIGINAL value is the proof that the request did not borrow it. */
typedef struct {
    pmix_event_t ev;
    pmix_lock_t lock;
    pmix_info_t *info;
    pmix_status_t rc;
    uint32_t sid;
} sess_shift_t;

static void register_session_on_progress(int sd, short args, void *cbdata)
{
    sess_shift_t *s = (sess_shift_t *) cbdata;
    uint32_t univ = 8;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_INFO_CREATE(s->info, 2);
    PMIX_INFO_LOAD(&s->info[0], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    /* a persistent entry: the caller keeps ownership of its string, so
     * a copy that merely pointed at it would read whatever the caller
     * later put there */
    PMIX_INFO_LOAD(&s->info[1], "pmix.test.ssnname", "original", PMIX_STRING);
    s->info[1].flags |= PMIX_INFO_PERSISTENT;
    s->rc = PMIx_server_register_session(s->sid, s->info, 2, NULL, NULL);
    /* the call has returned, so the array is ours to reuse */
    s->info[0].value.data.uint32 = 999;
    memcpy(s->info[1].value.data.string, "REUSED!!", 8);
    PMIX_WAKEUP_THREAD(&s->lock);
}

static void on_progress_nothing(int sd, short args, void *cbdata)
{
    sess_shift_t *s = (sess_shift_t *) cbdata;

    PMIX_HIDE_UNUSED_PARAMS(sd, args);
    PMIX_WAKEUP_THREAD(&s->lock);
}

static void test_session_registration_from_progress_thread(void)
{
    pmix_gds_base_module_t *mod;
    sess_shift_t s, barrier;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    uint32_t got = 0;
    char gotname[16] = "";

    fprintf(stdout, "\n-- session registration from the progress thread --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    memset(&s, 0, sizeof(s));
    s.sid = 4343;
    PMIX_CONSTRUCT_LOCK(&s.lock);
    PMIX_THREADSHIFT(&s, register_session_on_progress);
    PMIX_WAIT_THREAD(&s.lock);
    PMIX_DESTRUCT_LOCK(&s.lock);
    report("a blocking session registration from the progress thread is accepted",
           PMIX_SUCCESS == s.rc);

    /* anything queued ahead of this has run when it returns */
    memset(&barrier, 0, sizeof(barrier));
    PMIX_CONSTRUCT_LOCK(&barrier.lock);
    PMIX_THREADSHIFT(&barrier, on_progress_nothing);
    PMIX_WAIT_THREAD(&barrier.lock);
    PMIX_DESTRUCT_LOCK(&barrier.lock);
    /* the persistent entry's string is the caller's, so release it here */
    s.info[1].flags &= ~PMIX_INFO_PERSISTENT;
    PMIX_INFO_FREE(s.info, 2);

    peer = register_session_job("gds-sesreg-prog", s.sid, mod, &reply, &rc);
    if (NULL == peer || PMIX_SUCCESS != rc) {
        report("the session holds what was registered, not what the caller reused", false);
        if (NULL != peer) {
            PMIX_RELEASE(reply);
            PMIX_RELEASE(peer);
        }
        PMIx_server_deregister_session(s.sid, NULL, NULL);
        return;
    }
    PMIX_RELEASE(reply);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesreg-prog", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    /* the session's data comes back as the job's session array */
    PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
        pmix_info_t *sarr;
        size_t n;
        if (!PMIX_CHECK_KEY(kv, PMIX_SESSION_INFO_ARRAY) || NULL == kv->value ||
            PMIX_DATA_ARRAY != kv->value->type || NULL == kv->value->data.darray ||
            PMIX_INFO != kv->value->data.darray->type) {
            continue;
        }
        sarr = (pmix_info_t *) kv->value->data.darray->array;
        for (n = 0; n < kv->value->data.darray->size; n++) {
            if (PMIX_CHECK_KEY(&sarr[n], PMIX_UNIV_SIZE) &&
                PMIX_UINT32 == sarr[n].value.type) {
                got = sarr[n].value.data.uint32;
            }
            if (PMIX_CHECK_KEY(&sarr[n], "pmix.test.ssnname") &&
                PMIX_STRING == sarr[n].value.type && NULL != sarr[n].value.data.string) {
                snprintf(gotname, sizeof(gotname), "%s", sarr[n].value.data.string);
            }
        }
    }
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    report("the session holds what was registered, not what the caller reused",
           8 == got);
    if (8 != got) {
        fprintf(stdout, "        (universe size read back as %u)\n", (unsigned) got);
    }
    report("a persistent entry is copied too, not borrowed",
           0 == strcmp("original", gotname));
    if (0 != strcmp("original", gotname)) {
        fprintf(stdout, "        (name read back as \"%s\")\n", gotname);
    }

    PMIX_GDS_DEL_NSPACE(rc, "gds-sesreg-prog");
    PMIX_RELEASE(peer);
    PMIx_server_deregister_session(s.sid, NULL, NULL);
}

/* shmem3's modex generations, in one process.
 *
 * Each modex gets a segment of its own, and whether the previous one can
 * be dropped depends on what arrived: a cumulative contribution repeats
 * everything, so it supersedes what came before; a delta repeats
 * nothing, so the generation before it is still the only copy of what
 * the delta left out and has to stay answerable.
 *
 * That chain had no in-process coverage at all - it lives in
 * contrib/dockerswarm, which needs several nodes - so a change to how
 * generations are held could only be checked by reading. This drives it
 * with hand-built envelopes against a peer bound to shmem3, which is
 * enough to reach every part except the client's attach.
 *
 * The load-bearing case is the last one: after a DELTA that carries only
 * gen2, a fetch of gen1 must still find it. That value exists only in
 * the retired generation, so finding it is proof the chain was walked
 * rather than just the newest segment read.
 */
static void test_shmem3_modex_generations(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply, buf;
    pmix_server_trkr_t trk;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_rank_t remote[2] = {2, 3};
    uint32_t nprocs = 4;
    char *nodemap, *procmap;
    pmix_list_t nslist;
    pmix_nspace_caddy_t *nsc;
    pmix_namespace_t *nsptr;

    fprintf(stdout, "\n-- shmem3 modex generations --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    /* Two nodes, so ranks 2 and 3 are genuinely remote and their data
     * can only come from a modex. One node would make every rank local
     * and the modex would never be consulted. */
    if (0 > asprintf(&nodemap, "%s,gds-modexgen-node1", pmix_globals.hostname)) {
        return;
    }
    procmap = strdup("0-1;2-3");

    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, "gds-modexgen");
    rc = PMIx_server_register_nspace(ns, 2, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("a two-node job registers", false);
        return;
    }
    report("a two-node job registers", true);

    peer = mkgdspeer("gds-modexgen", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("its job segment builds", false);
        PMIX_RELEASE(peer);
        return;
    }
    report("its job segment builds", true);

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;

    /* mark_modex_complete packs a seg blob per namespace in this list -
     * pmix_server_op_replies.c builds the same thing from the fence's
     * participants. It is not optional: the implementation walks it. */
    PMIX_CONSTRUCT(&nslist, pmix_list_t);
    nsc = PMIX_NEW(pmix_nspace_caddy_t);
    PMIX_LIST_FOREACH (nsptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nsptr->nspace, "gds-modexgen")) {
            PMIX_RETAIN(nsptr);
            nsc->ns = nsptr;
            break;
        }
    }
    pmix_list_append(&nslist, &nsc->super);

    /* generation 1, cumulative, carrying gen1 */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_kv(&buf, "gds-modexgen", remote, 2,
                        "gds.modex.gen1", 111, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexgen", &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    report("the first modex generation stores", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (store_modex: %s)\n", PMIx_Error_string(rc));
        PMIX_RELEASE(peer);
        return;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
    PMIX_DESTRUCT(&buf);
    report("the first generation is published", PMIX_SUCCESS == rc);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexgen", 2);
    cb.proc = &proc;
    cb.key = "gds.modex.gen1";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("a remote rank's key reads out of the modex segment",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* generation 2, DELTA, carrying only gen2 - so gen1 survives only in
     * the generation retired behind it */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_kv(&buf, "gds-modexgen", remote, 2,
                        "gds.modex.gen2", 222, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexgen", &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    report("a delta generation stores", PMIX_SUCCESS == rc);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
    PMIX_DESTRUCT(&buf);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexgen", 2);
    cb.proc = &proc;
    cb.key = "gds.modex.gen2";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("the newest generation answers for its own key",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* the case the chain exists for */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexgen", 2);
    cb.proc = &proc;
    cb.key = "gds.modex.gen1";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("a retired generation still answers for a key the delta omitted",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
    if (PMIX_SUCCESS != rc || 1 != pmix_list_get_size(&cb.kvs)) {
        fprintf(stdout, "        (fetch: %s, %zu values)\n",
                PMIx_Error_string(rc), pmix_list_get_size(&cb.kvs));
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* generation 3, CUMULATIVE. This used to supersede every generation
     * behind it - release the current one and drop the retired chain -
     * so gen1 vanished here. Nothing is unmapped any more: a cumulative
     * contribution makes the older generations redundant rather than
     * wrong, and the walk simply stops at the newest segment holding the
     * key. Keeping them is what lets a reader walk the chain with no
     * lock, which is the whole reason for the change. */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_kv(&buf, "gds-modexgen", remote, 2,
                        "gds.modex.gen3", 333, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexgen", &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    report("a cumulative generation stores", PMIX_SUCCESS == rc);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
    PMIX_DESTRUCT(&buf);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexgen", 2);
    cb.proc = &proc;
    cb.key = "gds.modex.gen1";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    report("a cumulative generation does not take the chain away",
           PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
    if (PMIX_SUCCESS != rc || 1 != pmix_list_get_size(&cb.kvs)) {
        fprintf(stdout, "        (fetch: %s, %zu values)\n",
                PMIx_Error_string(rc), pmix_list_get_size(&cb.kvs));
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* generation 4, flagged COMPLETE, carrying only gen2: the sender had
     * dropped tombstones this set never saw, so whatever is held for the
     * rank and not in the blob - gen1 and gen3, in the older generations -
     * has to stop answering */
    {
        static const char *gone[] = {"gds.modex.gen1", "gds.modex.gen3"};
        size_t g;
        bool ok = true;

        no_blob_flags = PMIX_GDS_MODEX_COMPLETE;
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        rc = build_modex_kv(&buf, "gds-modexgen", remote, 2,
                            "gds.modex.gen2", 444, PMIX_COLLECT_YES);
        no_blob_flags = 0;
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexgen", &buf, &trk);
        }
        PMIX_DESTRUCT(&buf);
        report("a complete generation stores", PMIX_SUCCESS == rc);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "        (store_modex: %s)\n", PMIx_Error_string(rc));
        }
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
        PMIX_DESTRUCT(&buf);

        for (g = 0; g < 2; g++) {
            PMIX_CONSTRUCT(&cb, pmix_cb_t);
            PMIX_LOAD_PROCID(&proc, "gds-modexgen", 2);
            cb.proc = &proc;
            cb.key = (char *) gone[g];
            cb.copy = true;
            cb.scope = PMIX_SCOPE_UNDEF;
            PMIX_GDS_FETCH_KV(rc, peer, &cb);
            if (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs)) {
                ok = false;
                fprintf(stdout, "        (%s still reads)\n", gone[g]);
            }
            cb.key = NULL;
            cb.proc = NULL;
            PMIX_DESTRUCT(&cb);
        }
        report("a key a complete generation leaves out stops answering", ok);

        PMIX_CONSTRUCT(&cb, pmix_cb_t);
        PMIX_LOAD_PROCID(&proc, "gds-modexgen", 3);
        cb.proc = &proc;
        cb.key = "gds.modex.gen2";
        cb.copy = true;
        cb.scope = PMIX_SCOPE_UNDEF;
        PMIX_GDS_FETCH_KV(rc, peer, &cb);
        ok = (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs));
        if (ok) {
            pmix_kval_t *kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
            ok = (PMIX_UINT32 == kv->value->type && 444 == kv->value->data.uint32);
        }
        report("...and the key it carries reads its new value", ok);
        cb.key = NULL;
        cb.proc = NULL;
        PMIX_DESTRUCT(&cb);
    }

    /* A rank of our own - one we keep a modex log for. Our hash copy of
     * its data is what that log reads from, and it can be newer than a
     * fence result: here the rank re-committed own.k and committed
     * own.j while a fence over its older data was in flight. The result
     * carries own.k as a tombstone and is flagged complete; neither may
     * touch the hash copy. */
    {
        pmix_rank_info_t *rinfo = PMIX_NEW(pmix_rank_info_t);
        pmix_rank_t own2[1] = {2};
        pmix_kval_t tk, hk;
        pmix_value_t tv, hv;
        bool ok = true;
        const char *hkeys[] = {"own.k", "own.j"};
        size_t g;

        rinfo->pname.nspace = strdup("gds-modexgen");
        rinfo->pname.rank = 2;
        rinfo->modex_next_id = 2;
        pmix_list_append(&nsptr->ranks, &rinfo->super);
        PMIX_LOAD_PROCID(&proc, "gds-modexgen", 2);
        for (g = 0; g < 2; g++) {
            PMIX_VALUE_LOAD(&hv, "newer", PMIX_STRING);
            hk.key = (char *) hkeys[g];
            hk.value = &hv;
            PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_REMOTE, &hk);
            PMIX_VALUE_DESTRUCT(&hv);
            ok = ok && PMIX_SUCCESS == rc;
        }
        report("our hash copy holds a rank of ours' newer values", ok);

        PMIX_VALUE_CONSTRUCT(&tv); /* PMIX_UNDEF: a tombstone */
        tk.key = "own.k";
        tk.value = &tv;
        no_blob_flags = PMIX_GDS_MODEX_COMPLETE;
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        rc = build_modex_kvs(&buf, "gds-modexgen", own2, 1, &tk, 1, PMIX_COLLECT_YES);
        no_blob_flags = 0;
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexgen", &buf, &trk);
        }
        PMIX_DESTRUCT(&buf);
        report("an older complete result for it, with a tombstone, stores",
               PMIX_SUCCESS == rc);
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
        PMIX_DESTRUCT(&buf);

        ok = true;
        for (g = 0; g < 2; g++) {
            pmix_kval_t *kv;
            PMIX_CONSTRUCT(&cb, pmix_cb_t);
            cb.proc = &proc;
            cb.key = (char *) hkeys[g];
            cb.copy = true;
            cb.scope = PMIX_REMOTE;
            PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
            kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
            if (PMIX_SUCCESS != rc || pmix_list_get_end(&cb.kvs) == &kv->super ||
                NULL == kv->value || PMIX_STRING != kv->value->type ||
                0 != strcmp(kv->value->data.string, "newer")) {
                ok = false;
                fprintf(stdout, "        (%s no longer reads \"newer\")\n", hkeys[g]);
            }
            cb.key = NULL;
            cb.proc = NULL;
            PMIX_DESTRUCT(&cb);
        }
        report("...and our hash copy keeps both newer values", ok);
        pmix_list_remove_item(&nsptr->ranks, &rinfo->super);
        PMIX_RELEASE(rinfo);
    }

    PMIX_LIST_DESTRUCT(&nslist);
    PMIX_GDS_DEL_NSPACE(rc, "gds-modexgen");
    report("deregistering releases every generation", PMIX_SUCCESS == rc);
    PMIX_RELEASE(peer);
}

/* Fetch one key of rank 2's, as uint32. True if found, the value in *out. */
static bool fold_read(pmix_peer_t *peer, const char *key, uint32_t *out)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool ok = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexfold", 2);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_UINT32 == kv->value->type) {
            *out = kv->value->data.uint32;
            ok = true;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return ok;
}

/* Everything rank 2 published, counted: how many times "gds.fold.same"
 * comes back, and how many qualified values. */
static void fold_read_all(pmix_peer_t *peer, size_t *nsame, size_t *nqual)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    *nsame = 0;
    *nqual = 0;
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexfold", 2);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_REMOTE;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (PMIX_CHECK_KEY(kv, "gds.fold.same")) {
                ++*nsame;
            }
            if (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE)) {
                ++*nqual;
            }
        }
    }
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
}

/* How many of this process's segments of a kind it holds for the job -
 * one per generation the server still holds. A segment has no name on
 * disk once it is made: what holds it is the server's descriptor on it,
 * which /proc/self/fd shows under the name it was made with and
 * " (deleted)". See get_shmem3_backing_path() in gds_shmem3.c for that
 * name. SIZE_MAX if this process's descriptors cannot be read. */
static size_t count_segments(const char *nspace, const char *kind)
{
    char want[256], tail[32], target[PMIX_PATH_MAX];
    struct dirent *de;
    size_t n = 0, len, tlen;
    ssize_t got;
    char *del;
    DIR *d;

    snprintf(want, sizeof(want), "-%s.%s.", nspace, kind);
    snprintf(tail, sizeof(tail), ".%d", (int) getpid());
    tlen = strlen(tail);
    d = opendir("/proc/self/fd");
    if (NULL == d) {
        return SIZE_MAX;
    }
    while (NULL != (de = readdir(d))) {
        if ('.' == de->d_name[0]) {
            continue;
        }
        got = readlinkat(dirfd(d), de->d_name, target, sizeof(target) - 1);
        if (0 >= got) {
            continue;
        }
        target[got] = '\0';
        if (NULL != (del = strstr(target, " (deleted)"))) {
            *del = '\0';
        }
        len = strlen(target);
        if (NULL != strstr(target, want) && len > tlen &&
            0 == strcmp(target + len - tlen, tail)) {
            ++n;
        }
    }
    closedir(d);
    return n;
}

static size_t count_modex_segments(const char *nspace)
{
    return count_segments(nspace, "modexdata");
}

static size_t count_local_segments(const char *nspace)
{
    return count_segments(nspace, "localdata");
}

static size_t fold_count_segments(void)
{
    return count_modex_segments("gds-modexfold");
}

/* shmem3 holds at most max_generations modex generations.
 *
 * Every collecting fence used to add a generation, and every one was kept
 * mapped for the life of the job - a read walked all of them, and the
 * address space and segments grew with the number of fences. Now
 * the generation that would be one too many is built whole: everything
 * the chain answers for, replayed oldest first, with the contribution on
 * top. It replaces the chain, which is given back.
 *
 * So after 2K+1 generations the server must hold no more than K
 * segments (it holds one: the last generation was a whole one), and the
 * fold must lose nothing and duplicate nothing:
 *
 *   - a key published only in the first generation still reads back;
 *   - a key every generation replaced reads back at its newest value,
 *     and a NULL-key read returns it once;
 *   - a key a later generation deleted (a PMIX_UNDEF entry) stays gone;
 *   - two values with one key and different qualifiers, published in
 *     different generations, both come back from a NULL-key read. Before
 *     drop_shadowed() compared qualifiers, the newer one hid the older -
 *     that half is checked before the fold as well as after.
 */
static void test_shmem3_modex_fold(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, dir, *qarr;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply, buf;
    pmix_server_trkr_t trk;
    pmix_status_t rc = PMIX_SUCCESS;
    pmix_rank_t remote[2] = {2, 3};
    uint32_t nprocs = 4, got = 0, n, ngens;
    char *nodemap, *procmap, key[64];
    pmix_list_t nslist;
    pmix_nspace_caddy_t *nsc;
    pmix_namespace_t *nsptr;
    size_t K = 4, nsame, nqual, nfiles;
    const size_t *kp = NULL;
    int idx;
    bool ok;

    fprintf(stdout, "\n-- shmem3 modex generations are bounded --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }
    idx = pmix_mca_base_var_find("pmix", "gds", "shmem3", "max_generations");
    if (0 <= idx && PMIX_SUCCESS == pmix_mca_base_var_get_value(idx, &kp, NULL, NULL) &&
        NULL != kp && 0 < *kp) {
        K = *kp;
    }
    ngens = (uint32_t) (2 * K + 1);

    if (0 > asprintf(&nodemap, "%s,gds-modexfold-node1", pmix_globals.hostname)) {
        return;
    }
    procmap = strdup("0-1;2-3");
    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, "gds-modexfold");
    rc = PMIx_server_register_nspace(ns, 2, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("fold: a two-node job registers", false);
        return;
    }
    peer = mkgdspeer("gds-modexfold", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("fold: its job segment builds", false);
        PMIX_RELEASE(peer);
        return;
    }

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    PMIX_CONSTRUCT(&nslist, pmix_list_t);
    nsc = PMIX_NEW(pmix_nspace_caddy_t);
    PMIX_LIST_FOREACH (nsptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nsptr->nspace, "gds-modexfold")) {
            PMIX_RETAIN(nsptr);
            nsc->ns = nsptr;
            break;
        }
    }
    pmix_list_append(&nslist, &nsc->super);

    /* Generation n carries gds.fold.gen<n> = n and gds.fold.same = n.
     * The first also carries gds.fold.q = 10 qualified by qual=1, the
     * second gds.fold.q = 20 qualified by qual=2, and the third deletes
     * gds.fold.gen2. */
    for (n = 1; n <= ngens && PMIX_SUCCESS == rc; n++) {
        pmix_kval_t kvs[3];
        pmix_value_t vals[3];
        pmix_data_array_t darray;
        uint32_t q = 0, qv = 0;
        size_t nkvs = 2;

        snprintf(key, sizeof(key), "gds.fold.gen%u", (unsigned) n);
        PMIX_VALUE_LOAD(&vals[0], &n, PMIX_UINT32);
        kvs[0].key = key;
        kvs[0].value = &vals[0];
        PMIX_VALUE_LOAD(&vals[1], &n, PMIX_UINT32);
        kvs[1].key = "gds.fold.same";
        kvs[1].value = &vals[1];
        qarr = NULL;
        if (1 == n || 2 == n) {
            q = n;
            qv = 10 * n;
            PMIX_INFO_CREATE(qarr, 2);
            PMIX_INFO_LOAD(&qarr[0], "gds.fold.q", &qv, PMIX_UINT32);
            PMIX_INFO_LOAD(&qarr[1], "gds.fold.qual", &q, PMIX_UINT32);
            // The second generation's qualifier is marked, as make_copy()
            // in pmix_hash.c marks the ones a client contributes; the
            // first's is not, which is still a qualifier by position -
            // see test_qualified_unmarked().
            if (2 == n) {
                PMIX_INFO_SET_QUALIFIER(&qarr[1]);
            }
            darray.type = PMIX_INFO;
            darray.size = 2;
            darray.array = qarr;
            vals[2].type = PMIX_DATA_ARRAY;
            vals[2].data.darray = &darray;
            kvs[2].key = PMIX_QUALIFIED_VALUE;
            kvs[2].value = &vals[2];
            nkvs = 3;
        } else if (3 == n) {
            vals[2].type = PMIX_UNDEF;
            kvs[2].key = "gds.fold.gen2";
            kvs[2].value = &vals[2];
            nkvs = 3;
        }
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        rc = build_modex_kvs(&buf, "gds-modexfold", remote, 2, kvs, nkvs,
                             PMIX_COLLECT_YES);
        if (NULL != qarr) {
            PMIX_INFO_FREE(qarr, 2);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexfold", &buf, &trk);
        }
        PMIX_DESTRUCT(&buf);
        if (PMIX_SUCCESS == rc) {
            PMIX_CONSTRUCT(&buf, pmix_buffer_t);
            PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
            PMIX_DESTRUCT(&buf);
        }
        if (2 == n && 2 <= K) {
            /* both qualified values are on the chain, in two generations */
            fold_read_all(peer, &nsame, &nqual);
            report("fold: a NULL-key read returns a qualified value from each "
                   "generation", 2 == nqual);
            if (2 != nqual) {
                fprintf(stdout, "        (%zu qualified values)\n", nqual);
            }
        }
    }
    snprintf(key, sizeof(key), "%u generations store", (unsigned) ngens);
    report(key, PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (%s)\n", PMIx_Error_string(rc));
        PMIX_LIST_DESTRUCT(&nslist);
        PMIX_GDS_DEL_NSPACE(rc, "gds-modexfold");
        PMIX_RELEASE(peer);
        return;
    }

    nfiles = fold_count_segments();
    report("fold: no more than max_generations generations are kept", nfiles <= K);
    if (nfiles > K) {
        fprintf(stdout, "        (%zu segments, max_generations %zu)\n", nfiles, K);
    }

    ok = fold_read(peer, "gds.fold.gen1", &got) && 1 == got;
    report("fold: a key only the first generation carried reads back", ok);
    ok = true;
    for (n = 3; n <= ngens; n++) {
        snprintf(key, sizeof(key), "gds.fold.gen%u", (unsigned) n);
        if (!fold_read(peer, key, &got) || n != got) {
            ok = false;
            fprintf(stdout, "        (%s did not read back as %u)\n", key, (unsigned) n);
        }
    }
    report("fold: every generation's own key reads back", ok);
    ok = fold_read(peer, "gds.fold.same", &got) && ngens == got;
    report("fold: a key every generation replaced reads back at its newest", ok);
    if (!ok) {
        fprintf(stdout, "        (read back as %u)\n", (unsigned) got);
    }
    report("fold: a key a later generation deleted stays deleted",
           !fold_read(peer, "gds.fold.gen2", &got));
    fold_read_all(peer, &nsame, &nqual);
    report("fold: a NULL-key read returns the replaced key once", 1 == nsame);
    report("fold: both qualified values survive the fold", 2 == nqual);
    if (1 != nsame || 2 != nqual) {
        fprintf(stdout, "        (%zu copies, %zu qualified values)\n", nsame, nqual);
    }

    PMIX_LIST_DESTRUCT(&nslist);
    PMIX_GDS_DEL_NSPACE(rc, "gds-modexfold");
    report("fold: deregistering releases every generation",
           PMIX_SUCCESS == rc && 0 == fold_count_segments());
    PMIX_RELEASE(peer);
}

/* Read one key of a rank's from the modex chain alone: PMIX_REMOTE scope
 * with no visibility rule reads only that chain. True if it is there. */
static bool own_modex_holds(pmix_peer_t *peer, pmix_rank_t rank, const char *key)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_status_t rc;
    bool found;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-modexown", rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = PMIX_REMOTE;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    found = (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return found;
}

/* A rank of our own is kept out of the modex chain.
 *
 * Our own hash store holds such a rank's data at every scope, and nothing
 * reads it from the modex chain: a reader on our node reads it from the
 * local chain, one on another node from its own server's modex. So a
 * fence result's blob for one of our ranks is not stored there:
 *
 *   - a result carrying only our own ranks builds no generation at all -
 *     no segment appears;
 *   - a result carrying one of ours and a rank on another node builds one
 *     generation, which holds the other node's rank and not ours.
 */
static void test_shmem3_modex_skips_own(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply, buf;
    pmix_server_trkr_t trk;
    pmix_status_t rc;
    pmix_rank_t ownonly[1] = {1};
    pmix_rank_t mixed[2] = {1, 3};
    uint32_t nprocs = 4;
    char *nodemap, *procmap;
    pmix_list_t nslist;
    pmix_nspace_caddy_t *nsc;
    pmix_namespace_t *nsptr, *jobns = NULL;
    pmix_rank_info_t *rinfo;

    fprintf(stdout, "\n-- shmem3 modex skips our own ranks --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    /* ranks 0-1 on our node, 2-3 on another */
    if (0 > asprintf(&nodemap, "%s,gds-modexown-node1", pmix_globals.hostname)) {
        return;
    }
    procmap = strdup("0-1;2-3");
    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, "gds-modexown");
    rc = PMIx_server_register_nspace(ns, 2, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("own: a two-node job registers", false);
        return;
    }

    peer = mkgdspeer("gds-modexown", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("own: its job segment builds", false);
        PMIX_RELEASE(peer);
        return;
    }

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    PMIX_CONSTRUCT(&nslist, pmix_list_t);
    PMIX_LIST_FOREACH (nsptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nsptr->nspace, "gds-modexown")) {
            jobns = nsptr;
            break;
        }
    }
    if (NULL == jobns) {
        report("own: the job's namespace is known", false);
        PMIX_LIST_DESTRUCT(&nslist);
        PMIX_RELEASE(peer);
        return;
    }
    nsc = PMIX_NEW(pmix_nspace_caddy_t);
    PMIX_RETAIN(jobns);
    nsc->ns = jobns;
    pmix_list_append(&nslist, &nsc->super);

    /* rank 1 is a client of ours that has committed: the walker flags
     * its blob PMIX_GDS_MODEX_OWN */
    rinfo = PMIX_NEW(pmix_rank_info_t);
    rinfo->pname.nspace = strdup("gds-modexown");
    rinfo->pname.rank = 1;
    rinfo->modex_next_id = 1;
    pmix_list_append(&jobns->ranks, &rinfo->super);

    report("own: no modex generation before any fence",
           0 == count_modex_segments("gds-modexown"));

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_kv(&buf, "gds-modexown", ownonly, 1, "gds.own.first", 11,
                        PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexown", &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    if (PMIX_SUCCESS == rc) {
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
        PMIX_DESTRUCT(&buf);
    }
    report("own: a result of only our own ranks stores", PMIX_SUCCESS == rc);
    report("own: ...and builds no generation",
           0 == count_modex_segments("gds-modexown"));
    report("own: ...and the chain does not hold our rank",
           !own_modex_holds(peer, 1, "gds.own.first"));

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_kv(&buf, "gds-modexown", mixed, 2, "gds.own.second", 22,
                        PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, "gds-modexown", &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    if (PMIX_SUCCESS == rc) {
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
        PMIX_DESTRUCT(&buf);
    }
    report("own: a result with a rank of ours and another node's stores",
           PMIX_SUCCESS == rc);
    report("own: ...and builds one generation",
           1 == count_modex_segments("gds-modexown"));
    report("own: ...which holds the other node's rank",
           own_modex_holds(peer, 3, "gds.own.second"));
    report("own: ...and not ours", !own_modex_holds(peer, 1, "gds.own.second"));

    pmix_list_remove_item(&jobns->ranks, &rinfo->super);
    PMIX_RELEASE(rinfo);
    PMIX_LIST_DESTRUCT(&nslist);
    PMIX_GDS_DEL_NSPACE(rc, "gds-modexown");
    report("own: deregistering releases the generation",
           PMIX_SUCCESS == rc && 0 == count_modex_segments("gds-modexown"));
    PMIX_RELEASE(peer);
}

/* Commit one value for a local client, as pmix_server_commit does: tell
 * the namespace's module a change is coming, apply it to our own store,
 * then tell the module what was committed. A delete (PMIX_DEL_*) carries
 * no value; "val" is ignored for it. */
static pmix_status_t lscope_change(pmix_peer_t *peer, const char *nspace, pmix_rank_t rank,
                                   pmix_scope_t scope, const char *key, uint32_t val)
{
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    const bool del = (PMIX_DEL_LOCAL == scope || PMIX_DEL_REMOTE == scope ||
                      PMIX_DEL_GLOBAL == scope);

    PMIX_LOAD_PROCID(&proc, nspace, rank);
    kv = PMIX_NEW(pmix_kval_t);
    kv->key = strdup(key);
    if (!del) {
        PMIX_VALUE_CREATE(kv->value, 1);
        PMIX_VALUE_LOAD(kv->value, &val, PMIX_UINT32);
    }
    PMIX_GDS_LOCAL_COMMITTING(rc, peer->nptr, peer, &proc, scope, kv);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, kv);
    }
    if (PMIX_SUCCESS == rc && (PMIX_LOCAL == scope || PMIX_GLOBAL == scope)) {
        PMIX_GDS_LOCAL_COMMITTED(rc, peer->nptr, peer, &proc, kv);
    }
    if (PMIX_SUCCESS == rc && del) {
        PMIX_GDS_DEL_KEY(rc, peer->nptr, &proc, kv->key);
    }
    PMIX_RELEASE(kv);
    return rc;
}

static pmix_status_t lscope_commit(pmix_peer_t *peer, pmix_rank_t rank,
                                   pmix_scope_t scope, const char *key, uint32_t val)
{
    return lscope_change(peer, "gds-localscope", rank, scope, key, val);
}

/* Read one key of a rank's through the shmem3 module. "vis" asks for the
 * PMIx_Get visibility rule, "exact" for only what was put at exactly
 * "scope". True if found; its value goes in "*val". */
static bool lscope_read(pmix_peer_t *peer, pmix_rank_t rank, const char *key,
                        pmix_scope_t scope, bool vis, bool exact, uint32_t *val)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool found = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-localscope", rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = scope;
    cb.get_visibility = vis;
    cb.scope_exact = exact;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_UINT32 == kv->value->type) {
            *val = kv->value->data.uint32;
            found = true;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return found;
}

/* How many of a rank's "gds.ls." keys a NULL-key read returns. */
static size_t lscope_count(pmix_peer_t *peer, pmix_rank_t rank, pmix_scope_t scope,
                           bool vis, bool exact)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    size_t n = 0;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-localscope", rank);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = scope;
    cb.get_visibility = vis;
    cb.scope_exact = exact;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (NULL != kv->key && 0 == strncmp(kv->key, "gds.ls.", 7)) {
                n++;
            }
        }
    }
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return n;
}

/* A local generation keeps each value's scope.
 *
 * The local chain holds what this server's own clients committed at
 * PMIX_LOCAL and PMIX_GLOBAL scope. A generation keeps the two in
 * separate tables, as our own store does, so the server can tell a value
 * it may send to another node from one it may not:
 *
 *   - a reader on this node still sees both, by key and in a NULL-key
 *     read;
 *   - an exact read of one scope sees only that scope's value;
 *   - a PMIX_LOCAL put over a published PMIX_GLOBAL value lands in the
 *     next generation's PMIX_LOCAL table, and the old value is withdrawn;
 *   - a rank whose only data is PMIX_GLOBAL is still found by a search of
 *     every rank, even above the job's size.
 */
static void test_shmem3_local_scope(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    uint32_t nprocs = 4, got = 0;
    char *nodemap, *procmap;
    const size_t *kp = NULL;
    size_t K = 4;
    int idx;
    bool ok;

    fprintf(stdout, "\n-- shmem3 local generations keep scope --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    /* ranks 0-1 on our node, 2-3 on another */
    if (0 > asprintf(&nodemap, "%s,gds-localscope-node1", pmix_globals.hostname)) {
        return;
    }
    procmap = strdup("0-1;2-3");
    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, "gds-localscope");
    rc = PMIx_server_register_nspace(ns, 2, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("lscope: a two-node job registers", false);
        return;
    }

    peer = mkgdspeer("gds-localscope", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("lscope: its job segment builds", false);
        PMIX_RELEASE(peer);
        return;
    }

    rc = lscope_commit(peer, 1, PMIX_LOCAL, "gds.ls.local", 1);
    if (PMIX_SUCCESS == rc) {
        rc = lscope_commit(peer, 1, PMIX_GLOBAL, "gds.ls.global", 2);
    }
    if (PMIX_SUCCESS == rc) {
        /* above the job's size, and only PMIX_GLOBAL data */
        rc = lscope_commit(peer, 7, PMIX_GLOBAL, "gds.ls.high", 3);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    }
    report("lscope: a local generation builds",
           PMIX_SUCCESS == rc && 1 == count_local_segments("gds-localscope"));

    ok = lscope_read(peer, 1, "gds.ls.local", PMIX_SCOPE_UNDEF, true, false, &got) &&
         1 == got;
    report("lscope: a reader on our node sees the PMIX_LOCAL value", ok);
    ok = lscope_read(peer, 1, "gds.ls.global", PMIX_SCOPE_UNDEF, true, false, &got) &&
         2 == got;
    report("lscope: ...and the PMIX_GLOBAL one", ok);
    report("lscope: ...and both in a NULL-key read",
           2 == lscope_count(peer, 1, PMIX_SCOPE_UNDEF, true, false));

    ok = lscope_read(peer, 1, "gds.ls.local", PMIX_LOCAL, false, true, &got) && 1 == got;
    report("lscope: an exact PMIX_LOCAL read finds the PMIX_LOCAL value", ok);
    report("lscope: ...and not the PMIX_GLOBAL one",
           !lscope_read(peer, 1, "gds.ls.global", PMIX_LOCAL, false, true, &got));
    ok = lscope_read(peer, 1, "gds.ls.global", PMIX_GLOBAL, false, true, &got) && 2 == got;
    report("lscope: an exact PMIX_GLOBAL read finds the PMIX_GLOBAL value", ok);
    report("lscope: ...and not the PMIX_LOCAL one",
           !lscope_read(peer, 1, "gds.ls.local", PMIX_GLOBAL, false, true, &got));
    report("lscope: an exact NULL-key read returns one scope's values",
           1 == lscope_count(peer, 1, PMIX_LOCAL, false, true) &&
           1 == lscope_count(peer, 1, PMIX_GLOBAL, false, true));

    ok = lscope_read(peer, PMIX_RANK_UNDEF, "gds.ls.high", PMIX_LOCAL, false, false, &got) &&
         3 == got;
    report("lscope: a search of every rank finds a rank with only PMIX_GLOBAL data", ok);

    /* a PMIX_LOCAL put over the published PMIX_GLOBAL value */
    rc = lscope_commit(peer, 1, PMIX_LOCAL, "gds.ls.global", 5);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    }
    report("lscope: a PMIX_LOCAL put over a published PMIX_GLOBAL value builds",
           PMIX_SUCCESS == rc && 2 == count_local_segments("gds-localscope"));
    ok = lscope_read(peer, 1, "gds.ls.global", PMIX_LOCAL, false, true, &got) && 5 == got;
    report("lscope: ...the new value is in the PMIX_LOCAL table", ok);
    report("lscope: ...and the old one is withdrawn from the PMIX_GLOBAL table",
           !lscope_read(peer, 1, "gds.ls.global", PMIX_GLOBAL, false, true, &got));
    ok = lscope_read(peer, 1, "gds.ls.global", PMIX_SCOPE_UNDEF, true, false, &got) &&
         5 == got;
    report("lscope: ...and a reader on our node sees the new value", ok);

    /* Enough more generations that one is built whole. It is gathered
     * from every rank the chain holds - rank 7 among them, whose data is
     * all in PMIX_GLOBAL tables and is not pending - and keeps each
     * value's scope. */
    idx = pmix_mca_base_var_find("pmix", "gds", "shmem3", "max_generations");
    if (0 <= idx && PMIX_SUCCESS == pmix_mca_base_var_get_value(idx, &kp, NULL, NULL) &&
        NULL != kp && 0 < *kp) {
        K = *kp;
    }
    for (size_t g = 0; g <= K && PMIX_SUCCESS == rc; g++) {
        rc = lscope_commit(peer, 1, PMIX_LOCAL, "gds.ls.tick", (uint32_t) g);
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
        }
    }
    report("lscope: a whole generation builds",
           PMIX_SUCCESS == rc && count_local_segments("gds-localscope") <= K);
    ok = lscope_read(peer, 7, "gds.ls.high", PMIX_GLOBAL, false, true, &got) && 3 == got;
    report("lscope: ...and keeps a rank whose only data is PMIX_GLOBAL", ok);
    ok = lscope_read(peer, 1, "gds.ls.global", PMIX_LOCAL, false, true, &got) && 5 == got;
    report("lscope: ...and keeps the PMIX_LOCAL value in its table", ok);
    report("lscope: ...and not in the PMIX_GLOBAL one",
           !lscope_read(peer, 1, "gds.ls.global", PMIX_GLOBAL, false, true, &got));

    PMIX_GDS_DEL_NSPACE(rc, "gds-localscope");
    report("lscope: deregistering releases the generations",
           PMIX_SUCCESS == rc && 0 == count_local_segments("gds-localscope"));
    PMIX_RELEASE(peer);
}

/* ---------------------------------------------------------------------
 * The server holds one copy of what its own clients committed.
 * ------------------------------------------------------------------- */
#define OCNS "gds-shm3copy"

/* Does our own store hold this key of a rank's, at exactly this scope? */
static bool sc_hash_holds(pmix_rank_t rank, const char *key, pmix_scope_t scope)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_status_t rc;
    bool found;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, OCNS, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = scope;
    cb.scope_exact = true;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, pmix_globals.mypeer, &cb);
    found = (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return found;
}

/* The server's read of a rank's key at a scope - our own store, then the
 * namespace's module. True if found, with its uint32 value in "*val". */
static bool sc_read(pmix_rank_t rank, const char *key, pmix_scope_t scope, uint32_t *val)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool found = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, OCNS, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = scope;
    cb.copy = true;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_UINT32 == kv->value->type) {
            *val = kv->value->data.uint32;
            found = true;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return found;
}

/* Is a rank's data buffer "key" read at "scope", holding "want"? */
static bool sc_reads_dbuf(pmix_rank_t rank, const char *key, pmix_scope_t scope,
                          const char *want, size_t len)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_data_buffer_t *db;
    pmix_status_t rc;
    bool ok = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, OCNS, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = scope;
    cb.copy = true;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_DATA_BUFFER == kv->value->type &&
            NULL != (db = kv->value->data.dbuf) && NULL != db->unpack_ptr &&
            (size_t) (db->pack_ptr - db->unpack_ptr) == len &&
            0 == memcmp(db->unpack_ptr, want, len)) {
            ok = true;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return ok;
}

/* Is "key" read at "scope" with value "want"? want 0: not read at all. */
static bool sc_is(pmix_rank_t rank, const char *key, pmix_scope_t scope, uint32_t want)
{
    uint32_t got = 0;
    const bool found = sc_read(rank, key, scope, &got);

    return (0 == want) ? !found : (found && want == got);
}

/* How many "oc." keys a NULL-key server read of a rank at a scope returns,
 * and whether "key" is among them. */
static size_t sc_count(pmix_rank_t rank, pmix_scope_t scope, const char *key, bool *has)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    size_t n = 0;

    *has = false;
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, OCNS, rank);
    cb.proc = &proc;
    cb.scope = scope;
    cb.copy = true;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (NULL != kv->key && 0 == strncmp(kv->key, "oc.", 3)) {
                n++;
                if (0 == strcmp(kv->key, key)) {
                    *has = true;
                }
            }
        }
    }
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return n;
}

/* What a client on this node is shown: a read through the job's own
 * module, which reads the chain. True if "key" is read with value "val". */
static bool sc_chain_shows(pmix_peer_t *peer, pmix_rank_t rank, const char *key,
                           pmix_scope_t scope, uint32_t val)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool shown = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, OCNS, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = scope;
    cb.get_visibility = true;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (NULL != kv->value && PMIX_UINT32 == kv->value->type &&
                val == kv->value->data.uint32) {
                shown = true;
            }
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return shown;
}

/* Answer a direct modex for rank 1, as for another node's server. Returns
 * the status; "*has" says whether the answer carries "key". */
static pmix_status_t sc_dmodex(const char *required, const char *key, bool *has)
{
    pmix_proc_t proc;
    pmix_info_t info;
    pmix_buffer_t buf;
    pmix_kval_t *kv;
    pmix_status_t rc, urc;
    char *data = NULL;
    size_t sz = 0;
    int32_t cnt;
    bool wait;

    *has = false;
    PMIX_LOAD_PROCID(&proc, OCNS, 1);
    if (NULL != required) {
        PMIX_INFO_LOAD(&info, PMIX_REQUIRED_KEY, required, PMIX_STRING);
    }
    rc = pmix_server_dmodex_answer(&proc, (NULL == required) ? NULL : &info,
                                   (NULL == required) ? 0 : 1, &data, &sz, &wait);
    if (NULL != required) {
        PMIX_INFO_DESTRUCT(&info);
    }
    if (PMIX_SUCCESS != rc || NULL == data) {
        return rc;
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_LOAD_BUFFER(pmix_globals.mypeer, &buf, data, sz);
    do {
        kv = PMIX_NEW(pmix_kval_t);
        cnt = 1;
        PMIX_BFROPS_UNPACK(urc, pmix_globals.mypeer, &buf, kv, &cnt, PMIX_KVAL);
        if (PMIX_SUCCESS == urc && NULL != kv->key && 0 == strcmp(kv->key, key)) {
            *has = true;
        }
        PMIX_RELEASE(kv);
    } while (PMIX_SUCCESS == urc);
    PMIX_DESTRUCT(&buf);
    return rc;
}

/* Each change to a key whose PMIX_GLOBAL value the chain holds alone
 * leaves every reader the value it should see. */
static bool sc_matrix(void)
{
    return sc_is(1, "oc.g1", PMIX_LOCAL, 11) && sc_is(1, "oc.g1", PMIX_REMOTE, 10) &&
           sc_is(1, "oc.g2", PMIX_LOCAL, 20) && sc_is(1, "oc.g2", PMIX_REMOTE, 21) &&
           sc_is(1, "oc.g3", PMIX_LOCAL, 0) && sc_is(1, "oc.g3", PMIX_REMOTE, 30) &&
           sc_is(1, "oc.g4", PMIX_LOCAL, 40) && sc_is(1, "oc.g4", PMIX_REMOTE, 0);
}

/* Once a fence publishes what a server's own clients committed at
 * PMIX_LOCAL and PMIX_GLOBAL, the local chain holds the only copy:
 *
 *   - our own store no longer holds it - a data buffer included - but
 *     keeps what the rank put at PMIX_REMOTE;
 *   - the server's reads - pmix_gds_base_fetch_committed() - find each
 *     value at the scopes it was put for, and only those;
 *   - a direct modex answers with the PMIX_GLOBAL value, and says a
 *     PMIX_LOCAL-only key exists outside the reader's scope;
 *   - a change to a key whose PMIX_GLOBAL value the chain holds alone is
 *     applied as our store would have applied it: a PMIX_LOCAL put keeps
 *     the old value for other nodes, a PMIX_REMOTE put keeps it for this
 *     one, a PMIX_DEL_LOCAL keeps it for other nodes, a PMIX_DEL_REMOTE
 *     for this one - before the next fence, after it, and after a whole
 *     generation is built.
 */
static void test_shmem3_one_copy(void)
{
    pmix_gds_base_module_t *mod, *was;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_namespace_t *nsptr, *jobns = NULL;
    pmix_status_t rc;
    uint32_t nprocs = 4;
    char *nodemap, *procmap;
    const size_t *kp = NULL;
    size_t K = 4, n;
    int idx;
    bool has, ok;

    fprintf(stdout, "\n-- shmem3: the server holds one copy of its clients' data --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    /* ranks 0-1 on our node, 2-3 on another */
    if (0 > asprintf(&nodemap, "%s,gds-shm3copy-node1", pmix_globals.hostname)) {
        return;
    }
    procmap = strdup("0-1;2-3");
    PMIX_INFO_CREATE(info, 4);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    {
        /* the host's own word about rank 1, so the job's data answers for
         * it as it does in a real job */
        pmix_data_array_t *da = PMIx_Data_array_create(2, PMIX_INFO);
        pmix_info_t *iptr = (pmix_info_t *) da->array;
        pmix_rank_t r1 = 1;
        uint16_t lr = 1;

        PMIX_INFO_LOAD(&iptr[0], PMIX_RANK, &r1, PMIX_PROC_RANK);
        PMIX_INFO_LOAD(&iptr[1], PMIX_LOCAL_RANK, &lr, PMIX_UINT16);
        PMIX_LOAD_KEY(info[3].key, PMIX_PROC_INFO_ARRAY);
        info[3].value.type = PMIX_DATA_ARRAY;
        info[3].value.data.darray = da;
    }
    PMIX_LOAD_NSPACE(ns, OCNS);
    rc = PMIx_server_register_nspace(ns, 2, info, 4, NULL, NULL);
    PMIX_INFO_FREE(info, 4);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("onecopy: a two-node job registers", false);
        return;
    }
    PMIX_LIST_FOREACH (nsptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nsptr->nspace, OCNS)) {
            jobns = nsptr;
            break;
        }
    }
    if (NULL == jobns) {
        report("onecopy: the job's namespace is known", false);
        return;
    }
    /* what its clients' connection gives the namespace */
    was = jobns->compat.gds;
    jobns->compat.gds = mod;

    peer = mkgdspeer(OCNS, nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("onecopy: its job segment builds", false);
        goto cleanup;
    }

    rc = lscope_change(peer, OCNS, 1, PMIX_LOCAL, "oc.l", 1);
    if (PMIX_SUCCESS == rc) {
        rc = lscope_change(peer, OCNS, 1, PMIX_GLOBAL, "oc.g", 2);
    }
    if (PMIX_SUCCESS == rc) {
        rc = lscope_change(peer, OCNS, 1, PMIX_REMOTE, "oc.r", 3);
    }
    for (n = 1; n <= 4 && PMIX_SUCCESS == rc; n++) {
        char key[16];
        snprintf(key, sizeof(key), "oc.g%zu", n);
        rc = lscope_change(peer, OCNS, 1, PMIX_GLOBAL, key, (uint32_t) (10 * n));
    }
    if (PMIX_SUCCESS == rc) {
        /* a data buffer, once kept out of the segments */
        pmix_proc_t proc;
        pmix_kval_t *kv;
        pmix_data_buffer_t *db = PMIx_Data_buffer_create();

        PMIX_LOAD_PROCID(&proc, OCNS, 1);
        PMIx_Data_buffer_load(db, strdup("bytes"), 6);
        kv = PMIX_NEW(pmix_kval_t);
        kv->key = strdup("oc.buf");
        PMIX_VALUE_CREATE(kv->value, 1);
        PMIX_VALUE_LOAD(kv->value, db, PMIX_DATA_BUFFER);
        PMIx_Data_buffer_release(db);
        PMIX_GDS_LOCAL_COMMITTING(rc, peer->nptr, peer, &proc, PMIX_LOCAL, kv);
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_LOCAL, kv);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_LOCAL_COMMITTED(rc, peer->nptr, peer, &proc, kv);
        }
        PMIX_RELEASE(kv);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    }
    report("onecopy: a local generation is published", PMIX_SUCCESS == rc);

    report("onecopy: our store no longer holds a published PMIX_LOCAL value",
           !sc_hash_holds(1, "oc.l", PMIX_LOCAL));
    report("onecopy: ...nor a published PMIX_GLOBAL one",
           !sc_hash_holds(1, "oc.g", PMIX_GLOBAL));
    report("onecopy: ...but keeps the PMIX_REMOTE one", sc_hash_holds(1, "oc.r", PMIX_REMOTE));
    report("onecopy: ...nor a published data buffer", !sc_hash_holds(1, "oc.buf", PMIX_LOCAL));
    report("onecopy: a server read at PMIX_LOCAL finds the data buffer in the chain",
           sc_reads_dbuf(1, "oc.buf", PMIX_LOCAL, "bytes", 6));

    report("onecopy: a server read at PMIX_LOCAL finds the PMIX_LOCAL value",
           sc_is(1, "oc.l", PMIX_LOCAL, 1));
    report("onecopy: ...and the PMIX_GLOBAL one", sc_is(1, "oc.g", PMIX_LOCAL, 2));
    report("onecopy: ...and not the PMIX_REMOTE one", sc_is(1, "oc.r", PMIX_LOCAL, 0));
    report("onecopy: a server read at PMIX_REMOTE finds the PMIX_GLOBAL value",
           sc_is(1, "oc.g", PMIX_REMOTE, 2));
    report("onecopy: ...and the PMIX_REMOTE one", sc_is(1, "oc.r", PMIX_REMOTE, 3));
    report("onecopy: ...and not the PMIX_LOCAL one", sc_is(1, "oc.l", PMIX_REMOTE, 0));
    n = sc_count(1, PMIX_REMOTE, "oc.l", &has);
    report("onecopy: a NULL-key read at PMIX_REMOTE returns the six values for other nodes",
           6 == n && !has);
    if (6 != n || has) {
        fprintf(stdout, "        (%zu values, PMIX_LOCAL one %s)\n", n, has ? "among them" : "not");
    }
    n = sc_count(1, PMIX_LOCAL, "oc.r", &has);
    report("onecopy: a NULL-key read at PMIX_LOCAL returns the seven values for this node",
           7 == n && !has);
    if (7 != n || has) {
        fprintf(stdout, "        (%zu values, PMIX_REMOTE one %s)\n", n, has ? "among them" : "not");
    }

    rc = sc_dmodex("oc.g", "oc.g", &has);
    report("onecopy: a direct modex for the PMIX_GLOBAL key answers with it",
           PMIX_SUCCESS == rc && has);
    rc = sc_dmodex("oc.l", "oc.l", &has);
    report("onecopy: ...and for a PMIX_LOCAL-only key says it is out of scope",
           PMIX_ERR_EXISTS_OUTSIDE_SCOPE == rc);
    rc = sc_dmodex(NULL, "oc.g", &has);
    ok = (PMIX_SUCCESS == rc && has);
    rc = sc_dmodex(NULL, "oc.l", &has);
    report("onecopy: ...and for everything carries the PMIX_GLOBAL value, not the PMIX_LOCAL",
           ok && PMIX_SUCCESS == rc && !has);

    /* change each published PMIX_GLOBAL value a different way */
    rc = lscope_change(peer, OCNS, 1, PMIX_LOCAL, "oc.g1", 11);
    if (PMIX_SUCCESS == rc) {
        rc = lscope_change(peer, OCNS, 1, PMIX_REMOTE, "oc.g2", 21);
    }
    if (PMIX_SUCCESS == rc) {
        rc = lscope_change(peer, OCNS, 1, PMIX_DEL_LOCAL, "oc.g3", 0);
    }
    if (PMIX_SUCCESS == rc) {
        rc = lscope_change(peer, OCNS, 1, PMIX_DEL_REMOTE, "oc.g4", 0);
    }
    report("onecopy: four changes to published PMIX_GLOBAL values commit", PMIX_SUCCESS == rc);
    report("onecopy: ...and each reader sees what it should", sc_matrix());
    report("onecopy: ...and a client reading the chain is not shown a replaced value",
           sc_chain_shows(peer, 1, "oc.l", PMIX_LOCAL, 1) &&
           !sc_chain_shows(peer, 1, "oc.g1", PMIX_LOCAL, 10));
    PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    report("onecopy: ...and still does after the next fence publishes them",
           PMIX_SUCCESS == rc && sc_matrix());

    idx = pmix_mca_base_var_find("pmix", "gds", "shmem3", "max_generations");
    if (0 <= idx && PMIX_SUCCESS == pmix_mca_base_var_get_value(idx, &kp, NULL, NULL) &&
        NULL != kp && 0 < *kp) {
        K = *kp;
    }
    for (n = 0; n <= K && PMIX_SUCCESS == rc; n++) {
        rc = lscope_change(peer, OCNS, 1, PMIX_LOCAL, "oc.tick", (uint32_t) (n + 1));
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
        }
    }
    report("onecopy: a whole generation is built from the chain",
           PMIX_SUCCESS == rc && count_local_segments(OCNS) <= K);
    report("onecopy: ...and each reader still sees what it should", sc_matrix());
    report("onecopy: ...including the values published first",
           sc_is(1, "oc.l", PMIX_LOCAL, 1) && sc_is(1, "oc.g", PMIX_REMOTE, 2) &&
           sc_is(1, "oc.l", PMIX_REMOTE, 0));
    report("onecopy: ...and our store still holds none of them",
           !sc_hash_holds(1, "oc.l", PMIX_LOCAL) && !sc_hash_holds(1, "oc.g", PMIX_GLOBAL) &&
           !sc_hash_holds(1, "oc.tick", PMIX_LOCAL));

    /* a PMIX_REMOTE put over a key the chain holds only at PMIX_LOCAL
     * changes nothing this node reads, so the chain keeps answering */
    rc = lscope_change(peer, OCNS, 1, PMIX_REMOTE, "oc.l", 5);
    report("onecopy: a PMIX_REMOTE put over a published PMIX_LOCAL-only key commits",
           PMIX_SUCCESS == rc);
    report("onecopy: ...and a client reading the chain still reads the PMIX_LOCAL value",
           sc_chain_shows(peer, 1, "oc.l", PMIX_LOCAL, 1));
    report("onecopy: ...and the server reads each scope's value",
           sc_is(1, "oc.l", PMIX_LOCAL, 1) && sc_is(1, "oc.l", PMIX_REMOTE, 5));
    report("onecopy: ...and our store took only the new PMIX_REMOTE value",
           !sc_hash_holds(1, "oc.l", PMIX_LOCAL) && sc_hash_holds(1, "oc.l", PMIX_REMOTE));

cleanup:
    jobns->compat.gds = was;
    PMIX_GDS_DEL_NSPACE(rc, OCNS);
    report("onecopy: deregistering releases the generations",
           PMIX_SUCCESS == rc && 0 == count_local_segments(OCNS));
    PMIX_RELEASE(peer);
}

/* ---------------------------------------------------------------------
 * shmem3: what a re-put or a delete leaves behind
 *
 * Re-putting a key a published local generation holds, or deleting one,
 * records a tombstone so that readers stop taking the published copy.
 * Records used to be kept for the life of the job, one per re-put or
 * delete, and each was checked by a walk of all of them - so an
 * application re-putting its keys after each fence slowed the server
 * with every round. Now a delete of a key no segment holds records
 * nothing, and a whole generation drops the records it leaves nothing
 * to shadow. The count is read from what a newly attaching client is
 * handed, which carries every record.
 * --------------------------------------------------------------------- */
#define TBNS "gds-shm3tomb"
#define TB_NKEYS 300

static size_t tb_records(pmix_peer_t *peer)
{
    pmix_buffer_t *reply = PMIX_NEW(pmix_buffer_t);
    pmix_status_t rc;
    size_t n = 0;

    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    if (PMIX_SUCCESS == rc) {
        n = buffer_count(reply, "PMIX_GDS_SHMEM3_TOMBSTONE");
    }
    PMIX_RELEASE(reply);
    return n;
}

/* What a client is shown of a rank's key: a read through the job's own
 * segments, at "scope" - PMIX_LOCAL with the PMIx_Get visibility rule for
 * the local chain, PMIX_SCOPE_UNDEF for a remote rank's modex. Is "val"
 * among the values? val 0: is anything shown at all? */
static bool tb_shown(pmix_peer_t *peer, pmix_rank_t rank, const char *key, pmix_scope_t scope,
                     uint32_t val)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool shown = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, TBNS, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = scope;
    cb.get_visibility = (PMIX_LOCAL == scope);
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (0 == val || (NULL != kv->value && PMIX_UINT32 == kv->value->type &&
                             val == kv->value->data.uint32)) {
                shown = true;
            }
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return shown;
}

/* Does the server read rank 1's key at PMIX_LOCAL as "want"? 0: not at all. */
static bool tb_is(const char *key, uint32_t want)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    uint32_t got = 0;
    bool found = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, TBNS, 1);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = PMIX_LOCAL;
    cb.copy = true;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_UINT32 == kv->value->type) {
            got = kv->value->data.uint32;
            found = true;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return (0 == want) ? !found : (found && got == want);
}

/* Do all TB_NKEYS keys read as base + n? The first "skip" are not read. */
static bool tb_all(uint32_t base, size_t skip)
{
    char key[32];

    for (size_t n = skip; n < TB_NKEYS; n++) {
        snprintf(key, sizeof(key), "tb.k%zu", n);
        if (!tb_is(key, base + (uint32_t) n)) {
            fprintf(stdout, "        (%s does not read as %u)\n", key, base + (unsigned) n);
            return false;
        }
    }
    return true;
}

/* Is any of the TB_NKEYS keys shown to a client reading the chain with
 * the value base + n? Between a re-put and the next fence the server
 * reads the new value out of its own store, so this is the read that
 * depends on the records then. */
static bool tb_chain_shows_any(pmix_peer_t *peer, uint32_t base)
{
    char key[32];

    for (size_t n = 0; n < TB_NKEYS; n++) {
        snprintf(key, sizeof(key), "tb.k%zu", n);
        if (tb_shown(peer, 1, key, PMIX_LOCAL, base + (uint32_t) n)) {
            fprintf(stdout, "        (%s is shown as %u)\n", key, base + (unsigned) n);
            return true;
        }
    }
    return false;
}

/* Commit rank 1's "tb.q" = val, qualified by "tb.qual" = 9, as
 * lscope_change() commits a plain one. */
static pmix_status_t tb_put_qualified(pmix_peer_t *peer, uint32_t val)
{
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_data_array_t *da;
    pmix_info_t *iptr;
    pmix_status_t rc;
    uint32_t q = 9;

    PMIX_LOAD_PROCID(&proc, TBNS, 1);
    da = PMIx_Data_array_create(2, PMIX_INFO);
    iptr = (pmix_info_t *) da->array;
    PMIX_INFO_LOAD(&iptr[0], "tb.q", &val, PMIX_UINT32);
    PMIX_INFO_LOAD(&iptr[1], "tb.qual", &q, PMIX_UINT32);
    PMIX_INFO_SET_QUALIFIER(&iptr[1]);
    kv = PMIX_NEW(pmix_kval_t);
    kv->key = strdup(PMIX_QUALIFIED_VALUE);
    PMIX_VALUE_CREATE(kv->value, 1);
    kv->value->type = PMIX_DATA_ARRAY;
    kv->value->data.darray = da;
    PMIX_GDS_LOCAL_COMMITTING(rc, peer->nptr, peer, &proc, PMIX_LOCAL, kv);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_LOCAL, kv);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_LOCAL_COMMITTED(rc, peer->nptr, peer, &proc, kv);
    }
    PMIX_RELEASE(kv);
    return rc;
}

/* Does the server read rank 1's qualified "tb.q" as "want"? */
static bool tb_qualified_is(uint32_t want)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t qual;
    pmix_kval_t *kv;
    pmix_info_t *iptr;
    size_t ni;
    pmix_status_t rc;
    uint32_t q = 9;
    bool right = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, TBNS, 1);
    PMIX_INFO_LOAD(&qual, "tb.qual", &q, PMIX_UINT32);
    PMIX_INFO_SET_QUALIFIER(&qual);
    cb.proc = &proc;
    cb.key = "tb.q";
    cb.scope = PMIX_LOCAL;
    cb.copy = true;
    cb.info = &qual;
    cb.ninfo = 1;
    rc = pmix_gds_base_fetch_committed(NULL, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        right = (PMIX_CHECK_KEY(kv, PMIX_QUALIFIED_VALUE) &&
                 pmix_gds_base_info_array(kv->value, &iptr, &ni) && 0 < ni &&
                 PMIX_UINT32 == iptr[0].value.type && want == iptr[0].value.data.uint32);
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&qual);
    return right;
}

/* Is the job-level "tb.job" shown to a client reading the job segment? */
static bool tb_job_shown(pmix_peer_t *peer)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_status_t rc;
    bool shown;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, TBNS, PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = "tb.job";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    shown = (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs));
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return shown;
}

/* Withdraw rank's key as a client does when its server tells it to:
 * del_key() on a process that is not a server. Nothing else runs while
 * the role is changed. */
static pmix_status_t tb_client_del(pmix_peer_t *peer, const char *nspace, pmix_rank_t rank,
                                   const char *key)
{
    const uint32_t role = pmix_globals.mypeer->proc_type.type;
    pmix_proc_t proc;
    pmix_status_t rc;

    pmix_globals.mypeer->proc_type.type = PMIX_PROC_CLIENT;
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    PMIX_GDS_DEL_KEY(rc, peer->nptr, &proc, key);
    pmix_globals.mypeer->proc_type.type = role;
    return rc;
}

/* Hand the module a job-info reply carrying one record, as a client
 * attaching is handed the server's, and say how many records there are
 * afterwards. */
static size_t tb_deliver_record(pmix_peer_t *peer, pmix_gds_base_module_t *mod,
                                const char *record)
{
    pmix_buffer_t buf;
    pmix_kval_t kv;
    pmix_value_t val;
    pmix_status_t rc;

    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_VALUE_LOAD(&val, record, PMIX_STRING);
    kv.key = "PMIX_GDS_SHMEM3_TOMBSTONE";
    kv.value = &val;
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &buf, &kv, 1, PMIX_KVAL);
    PMIX_VALUE_DESTRUCT(&val);
    if (PMIX_SUCCESS == rc) {
        /* it describes no segment, so it is refused as job data; the
         * record in it is taken first, or not at all */
        (void) mod->store_job_info(TBNS, &buf);
    }
    PMIX_DESTRUCT(&buf);
    return tb_records(peer);
}

/* A second thread reading rank 1's keys the way an application thread
 * does - through the module's fetch, which takes no lock - while the
 * main thread adds records and the index grows under it. Each key reads
 * as its published value or not at all, and once it has read as not at
 * all it stays that way: records are only added while this runs. */
typedef struct {
    pmix_peer_t *peer;
    atomic_int stop;
    atomic_size_t passes;
    size_t wrong;
    bool hidden[TB_NKEYS];
} tb_reader_t;

static void *tb_reader(void *arg)
{
    tb_reader_t *const r = arg;
    char key[32];

    while (!r->stop) {
        for (size_t n = 0; n < TB_NKEYS; n++) {
            pmix_cb_t cb;
            pmix_proc_t proc;
            pmix_kval_t *kv;
            pmix_status_t rc;
            bool seen = false;

            snprintf(key, sizeof(key), "tb.k%zu", n);
            PMIX_CONSTRUCT(&cb, pmix_cb_t);
            PMIX_LOAD_PROCID(&proc, TBNS, 1);
            cb.proc = &proc;
            cb.key = key;
            cb.scope = PMIX_LOCAL;
            cb.get_visibility = true;
            cb.copy = true;
            PMIX_GDS_FETCH_KV(rc, r->peer, &cb);
            if (PMIX_SUCCESS == rc) {
                PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
                    if (NULL == kv->value || PMIX_UINT32 != kv->value->type ||
                        1000 + n != kv->value->data.uint32) {
                        r->wrong++;
                    }
                    seen = true;
                }
            }
            if (seen && r->hidden[n]) {
                r->wrong++;
            }
            if (!seen) {
                r->hidden[n] = true;
            }
            cb.key = NULL;
            cb.proc = NULL;
            PMIX_DESTRUCT(&cb);
        }
        r->passes++;
    }
    return NULL;
}

static pmix_status_t tb_put_all(pmix_peer_t *peer, uint32_t base)
{
    pmix_status_t rc = PMIX_SUCCESS;
    char key[32];

    for (size_t n = 0; n < TB_NKEYS && PMIX_SUCCESS == rc; n++) {
        snprintf(key, sizeof(key), "tb.k%zu", n);
        rc = lscope_change(peer, TBNS, 1, PMIX_LOCAL, key, base + (uint32_t) n);
    }
    return rc;
}

static void test_shmem3_tombstones(void)
{
    pmix_gds_base_module_t *mod, *was;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_namespace_t *nsptr, *jobns = NULL;
    pmix_status_t rc;
    pmix_buffer_t buf;
    pmix_server_trkr_t trk;
    pmix_list_t nslist;
    pmix_nspace_caddy_t *nsc;
    pmix_rank_t remote[2] = {2, 3};
    uint32_t nprocs = 4;
    char *nodemap, *procmap;
    const size_t *kp = NULL;
    size_t K = 4, n;
    int idx;

    fprintf(stdout, "\n-- shmem3: a re-put or delete leaves only the records it needs --\n");
    PMIX_CONSTRUCT(&nslist, pmix_list_t);

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }
    idx = pmix_mca_base_var_find("pmix", "gds", "shmem3", "max_generations");
    if (0 <= idx && PMIX_SUCCESS == pmix_mca_base_var_get_value(idx, &kp, NULL, NULL) &&
        NULL != kp && 0 < *kp) {
        K = *kp;
    }

    /* ranks 0-1 here, 2-3 on another node, whose data comes by modex */
    if (0 > asprintf(&nodemap, "%s,gds-shm3tomb-node1", pmix_globals.hostname)) {
        PMIX_DESTRUCT(&nslist);
        return;
    }
    procmap = strdup("0-1;2-3");
    PMIX_INFO_CREATE(info, 4);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    {
        uint32_t five = 5;
        PMIX_INFO_LOAD(&info[3], "tb.job", &five, PMIX_UINT32);
    }
    PMIX_LOAD_NSPACE(ns, TBNS);
    rc = PMIx_server_register_nspace(ns, 2, info, 4, NULL, NULL);
    PMIX_INFO_FREE(info, 4);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("tombstones: a job registers", false);
        PMIX_DESTRUCT(&nslist);
        return;
    }
    PMIX_LIST_FOREACH (nsptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nsptr->nspace, TBNS)) {
            jobns = nsptr;
            break;
        }
    }
    if (NULL == jobns) {
        report("tombstones: the job's namespace is known", false);
        PMIX_DESTRUCT(&nslist);
        return;
    }
    nsc = PMIX_NEW(pmix_nspace_caddy_t);
    PMIX_RETAIN(jobns);
    nsc->ns = jobns;
    pmix_list_append(&nslist, &nsc->super);
    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    was = jobns->compat.gds;
    jobns->compat.gds = mod;
    peer = mkgdspeer(TBNS, nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("tombstones: its job segment builds", false);
        goto cleanup;
    }

    rc = tb_put_all(peer, 1000);
    if (PMIX_SUCCESS == rc) {
        rc = lscope_change(peer, TBNS, 1, PMIX_LOCAL, "tb.q", 1);
    }
    if (PMIX_SUCCESS == rc) {
        rc = tb_put_qualified(peer, 2);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    }
    report("tombstones: a local generation of many keys is published",
           PMIX_SUCCESS == rc && tb_all(1000, 0));
    report("...and nothing is recorded", 0 == tb_records(peer));
    report("...and a client is shown the job-level key", tb_job_shown(peer));
    report("...and the published values", tb_chain_shows_any(peer, 1000));

    /* a modex generation, carrying a remote rank's key */
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_kv(&buf, TBNS, remote, 2, "tb.mx", 8, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, TBNS, &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    if (PMIX_SUCCESS == rc) {
        PMIX_CONSTRUCT(&buf, pmix_buffer_t);
        PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
        PMIX_DESTRUCT(&buf);
    }
    report("tombstones: a modex generation is published",
           PMIX_SUCCESS == rc && tb_shown(peer, 2, "tb.mx", PMIX_SCOPE_UNDEF, 8));

    rc = lscope_change(peer, TBNS, 1, PMIX_DEL_LOCAL, "tb.never", 0);
    report("tombstones: a delete of a key never stored commits", PMIX_SUCCESS == rc);
    report("...and records nothing", 0 == tb_records(peer));

    {
        tb_reader_t *r = calloc(1, sizeof(*r));
        pthread_t tid;
        size_t before = 0, during = 0;
        bool started = false;

        if (NULL != r) {
            r->peer = peer;
            started = (0 == pthread_create(&tid, NULL, tb_reader, r));
        }
        if (started) {
            /* one whole pass first, so the reads overlap the growth */
            while (0 == r->passes) {
                usleep(100);
            }
            before = r->passes;
        }
        rc = tb_put_all(peer, 2000);
        if (started) {
            during = r->passes - before;
            r->stop = 1;
            pthread_join(tid, NULL);
        }
        report("tombstones: re-putting every published key commits", PMIX_SUCCESS == rc);
        report("...while another thread reads every key, through the index growing twice",
               started && 0 < during && 0 == r->wrong);
        if (NULL != r && (0 == during || 0 != r->wrong)) {
            fprintf(stdout, "        (%zu passes during the re-puts, %zu wrong answers)\n",
                    during, r->wrong);
        }
        free(r);
    }
    report("...and each reads back new", tb_all(2000, 0));
    report("...and a client reading the chain is shown none of the published values",
           !tb_chain_shows_any(peer, 1000));
    n = tb_records(peer);
    report("...with one record per key withdrawn", TB_NKEYS == n);
    if (TB_NKEYS != n) {
        fprintf(stdout, "        (%zu records)\n", n);
    }
    /* the re-put takes back every value of its key, so the qualified
     * one has to come back with the plain one it shares a key with */
    rc = lscope_change(peer, TBNS, 1, PMIX_LOCAL, "tb.q", 3);
    report("tombstones: re-putting a key that also has a qualified value commits",
           PMIX_SUCCESS == rc && tb_is("tb.q", 3));
    report("...and the qualified value still reads", tb_qualified_is(2));

    /* a host withdraws a job-level key at PMIX_RANK_WILDCARD; the job
     * segment, which is never rebuilt, goes on holding it */
    {
        pmix_proc_t wild;
        PMIX_LOAD_PROCID(&wild, TBNS, PMIX_RANK_WILDCARD);
        PMIX_GDS_DEL_KEY(rc, peer->nptr, &wild, "tb.job");
    }
    report("tombstones: withdrawing a job-level key records it",
           PMIX_SUCCESS == rc && TB_NKEYS + 2 == tb_records(peer));
    report("...and a client is not shown it", !tb_job_shown(peer));

    /* and a remote rank's key, which only the modex holds */
    {
        pmix_proc_t r2;
        PMIX_LOAD_PROCID(&r2, TBNS, 2);
        PMIX_GDS_DEL_KEY(rc, peer->nptr, &r2, "tb.mx");
    }
    report("tombstones: withdrawing a modex key records it",
           PMIX_SUCCESS == rc && TB_NKEYS + 3 == tb_records(peer));
    report("...and a client is not shown it", !tb_shown(peer, 2, "tb.mx", PMIX_SCOPE_UNDEF, 0));

    rc = lscope_change(peer, TBNS, 1, PMIX_DEL_LOCAL, "tb.k0", 0);
    report("tombstones: deleting one of them commits", PMIX_SUCCESS == rc);
    report("...and it reads as gone, the others as before",
           tb_is("tb.k0", 0) && tb_all(2000, 1));

    /* each fence brings a new key, so each builds a generation, and one
     * of them is whole: the chain then holds fewer than K + 2. Nothing is
     * re-put after the last. */
    for (n = 0; n <= K && PMIX_SUCCESS == rc; n++) {
        char key[32];
        snprintf(key, sizeof(key), "tb.tick%zu", n);
        rc = lscope_change(peer, TBNS, 1, PMIX_LOCAL, key, (uint32_t) (n + 1));
        if (PMIX_SUCCESS == rc) {
            PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
        }
    }
    report("tombstones: fences up to a whole generation build",
           PMIX_SUCCESS == rc && count_local_segments(TBNS) <= K);
    n = tb_records(peer);
    report("...which drops every record it leaves nothing to shadow, keeping the job-level "
           "and modex ones", 2 == n);
    report("...so a client is still not shown the withdrawn job-level key", !tb_job_shown(peer));
    report("...nor the withdrawn modex key", !tb_shown(peer, 2, "tb.mx", PMIX_SCOPE_UNDEF, 0));
    if (2 != n) {
        fprintf(stdout, "        (%zu records)\n", n);
    }
    report("...and every key still reads as it should",
           tb_is("tb.k0", 0) && tb_all(2000, 1));
    report("...and a client reading the whole generation is shown the current values",
           tb_shown(peer, 1, "tb.k5", PMIX_LOCAL, 2005) && !tb_shown(peer, 1, "tb.k0", PMIX_LOCAL, 0));
    report("...and the qualified value still reads", tb_qualified_is(2));

    rc = lscope_change(peer, TBNS, 1, PMIX_LOCAL, "tb.k1", 7);
    report("tombstones: a re-put after it records one again",
           PMIX_SUCCESS == rc && 3 == tb_records(peer) && tb_is("tb.k1", 7));

    /* a client holding a modex generation takes the server's test */
    rc = tb_client_del(peer, TBNS, 1, "tb.never");
    report("tombstones: a client holding a modex generation records no key it does not hold",
           PMIX_SUCCESS == rc && 3 == tb_records(peer));
    rc = tb_client_del(peer, TBNS, 1, "tb.k2");
    report("...and records one it holds", PMIX_SUCCESS == rc && 4 == tb_records(peer));

    /* a record handed over in the job-info reply names a decimal rank */
    {
        static const char *bad[] = {TBNS ":1x:tb.k3", TBNS ":-1:tb.k3", TBNS ": 1:tb.k3",
                                    TBNS ":+1:tb.k3", TBNS ":4294967296:tb.k3",
                                    TBNS ":4294967295:tb.k3", TBNS "::tb.k3"};
        const size_t had = tb_records(peer);
        bool none = true;
        for (size_t b = 0; b < sizeof(bad) / sizeof(bad[0]); b++) {
            n = tb_deliver_record(peer, mod, bad[b]);
            if (had != n) {
                fprintf(stdout, "        (\"%s\" was taken)\n", bad[b]);
                none = false;
            }
        }
        report("tombstones: a handed-over record whose rank is not a rank is refused", none);
        report("...and one whose rank is",
               none && had + 1 == tb_deliver_record(peer, mod, TBNS ":1:tb.k3"));
    }

cleanup:
    PMIX_LIST_DESTRUCT(&nslist);
    jobns->compat.gds = was;
    PMIX_GDS_DEL_NSPACE(rc, TBNS);
    PMIX_RELEASE(peer);
}

/* Fetch one modex key for a rank and say whether it holds the value
 * build_modex_nkv() gave it. */
static bool modex_key_reads_back(pmix_peer_t *peer, const char *nspace,
                                 pmix_rank_t rank, size_t k)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    char key[PMIX_MAX_KEYLEN + 1];
    bool ok = false;

    snprintf(key, sizeof(key), "gds.modex.k%zu", k);
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    cb.proc = &proc;
    cb.key = key;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        ok = (NULL != kv->value && PMIX_UINT32 == kv->value->type &&
              (uint32_t) k == kv->value->data.uint32);
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return ok;
}

static FILE *outgrow_capture_begin(int *saved_out, int *saved_err);
static void outgrow_capture_end(FILE *log, int saved_out, int saved_err, int failed_before);
static int count_in_log(FILE *log, long from, const char *needle);

/* A modex segment is sized before anything is stored in it, from an
 * estimate built on the first blob that arrives - and the allocator
 * behind it cannot grow. So the estimate is only an estimate: a
 * contribution whose later blobs are much larger than its first, or
 * that carries a great many small keys, needs more than it reserved.
 *
 * The store has to succeed anyway, in a larger segment. Rank 2's blob
 * here holds one key and rank 3's holds thousands, so a segment sized
 * from rank 2 cannot hold rank 3. Every key of both ranks must read back
 * afterwards, and the generation after it must still build - the
 * replacement segment takes the same name and slot as the one it
 * replaced. A store that is done again has not failed, so it may not
 * print an error.
 */
static void test_shmem3_modex_outgrows_estimate(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t *info, dir;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply, buf;
    pmix_server_trkr_t trk;
    pmix_status_t rc;
    pmix_rank_t remote[2] = {2, 3};
    size_t nkeys[2] = {1, 5000};
    size_t k;
    bool all;
    uint32_t nprocs = 4;
    char *nodemap, *procmap;
    pmix_list_t nslist;
    pmix_nspace_caddy_t *nsc;
    pmix_namespace_t *nsptr;
    const char *nsname = "gds-modexbig";
    FILE *log = NULL;
    int saved_out = -1, saved_err = -1, failed_before = nfail;

    fprintf(stdout, "\n-- shmem3 modex larger than its estimate --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    /* two nodes, so ranks 2 and 3 are remote - see
     * test_shmem3_modex_generations() */
    if (0 > asprintf(&nodemap, "%s,gds-modexbig-node1", pmix_globals.hostname)) {
        return;
    }
    procmap = strdup("0-1;2-3");

    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, nsname);
    rc = PMIx_server_register_nspace(ns, 2, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("a two-node job registers", false);
        return;
    }

    peer = mkgdspeer(nsname, nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    if (PMIX_SUCCESS != rc) {
        report("its job segment builds", false);
        PMIX_RELEASE(peer);
        return;
    }

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    PMIX_CONSTRUCT(&nslist, pmix_list_t);
    nsc = PMIX_NEW(pmix_nspace_caddy_t);
    PMIX_LIST_FOREACH (nsptr, &pmix_globals.nspaces, pmix_namespace_t) {
        if (0 == strcmp(nsptr->nspace, nsname)) {
            PMIX_RETAIN(nsptr);
            nsc->ns = nsptr;
            break;
        }
    }
    pmix_list_append(&nslist, &nsc->super);

    /* the framework's output stream is closed at verbosity 0 */
    log = outgrow_capture_begin(&saved_out, &saved_err);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_nkv(&buf, nsname, remote, nkeys, 2);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, nsname, &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    report("a modex larger than its first blob suggests stores", PMIX_SUCCESS == rc);
    if (NULL == log) {
        fprintf(stdout, "    SKIP  cannot capture the gds output\n");
    } else {
        report("...after building it again larger",
               0 < count_in_log(log, 0, "building it again at twice"));
        report("...without reporting an error", 0 == count_in_log(log, 0, "PMIX ERROR"));
        outgrow_capture_end(log, saved_out, saved_err, failed_before);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (store_modex: %s)\n", PMIx_Error_string(rc));
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
    PMIX_DESTRUCT(&buf);
    report("it is published", PMIX_SUCCESS == rc);

    report("the small blob's key reads back",
           modex_key_reads_back(peer, nsname, 2, 0));
    all = true;
    for (k = 0; all && k < nkeys[1]; k++) {
        all = modex_key_reads_back(peer, nsname, 3, k);
    }
    report("every key of the large blob reads back", all);
    if (!all) {
        fprintf(stdout, "        (first missing: gds.modex.k%zu)\n", k - 1);
    }

    /* the next generation builds behind it */
    nkeys[0] = 2;
    nkeys[1] = 1;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_nkv(&buf, nsname, remote, nkeys, 2);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, nsname, &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    report("the next generation stores", PMIX_SUCCESS == rc);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
    PMIX_DESTRUCT(&buf);
    report("its new key reads back", modex_key_reads_back(peer, nsname, 2, 1));
    report("the earlier generation still answers",
           modex_key_reads_back(peer, nsname, 3, nkeys[1] + 100));

    /* a complete generation carrying one key per rank. Rank 3's 4999
     * others each need a tombstone in it, far past what the first blob
     * suggests, so the segment fills and is rebuilt - and the rebuild
     * walks the payload, and stores those tombstones, again. */
    nkeys[0] = 1;
    nkeys[1] = 1;
    no_blob_flags = PMIX_GDS_MODEX_COMPLETE;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    rc = build_modex_nkv(&buf, nsname, remote, nkeys, 2);
    no_blob_flags = 0;
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, nsname, &buf, &trk);
    }
    PMIX_DESTRUCT(&buf);
    report("a complete generation that outgrows its estimate stores", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (store_modex: %s)\n", PMIx_Error_string(rc));
    }
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    PMIX_GDS_MARK_MODEX_COMPLETE(rc, peer, &nslist, &buf);
    PMIX_DESTRUCT(&buf);
    report("...each rank's carried key still reads",
           modex_key_reads_back(peer, nsname, 2, 0) && modex_key_reads_back(peer, nsname, 3, 0));
    all = !modex_key_reads_back(peer, nsname, 2, 1);
    for (k = 1; all && k < 5000; k++) {
        all = !modex_key_reads_back(peer, nsname, 3, k);
    }
    report("...and every key it left out is gone", all);
    if (!all) {
        fprintf(stdout, "        (first still reading: gds.modex.k%zu)\n", k - 1);
    }

    PMIX_LIST_DESTRUCT(&nslist);
    PMIX_GDS_DEL_NSPACE(rc, nsname);
    report("deregistering releases every generation", PMIX_SUCCESS == rc);
    PMIX_RELEASE(peer);
}

/* Register a job whose session array carries a caller-supplied set of
 * keys - which is how a host that has not adopted
 * PMIx_server_register_session describes a session, and the only way it
 * can ever update one. */
static pmix_peer_t *register_job_with_session_info(const char *nsname,
                                                   uint32_t sid,
                                                   pmix_info_t *sess,
                                                   size_t nsess,
                                                   pmix_gds_base_module_t *mod,
                                                   pmix_buffer_t **reply,
                                                   pmix_status_t *rc)
{
    pmix_info_t *info, *iptr;
    pmix_data_array_t *array;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    uint32_t nprocs = 2;
    char *nodemap = strdup(pmix_globals.hostname);
    char *procmap = strdup("0-1");

    PMIX_INFO_CREATE(info, 4);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);

    /* session id first, then the caller's keys - the shape every host
     * uses for a session array */
    PMIX_INFO_CREATE(iptr, nsess + 1);
    PMIX_INFO_LOAD(&iptr[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    for (size_t n = 0; n < nsess; n++) {
        PMIX_INFO_XFER(&iptr[n + 1], &sess[n]);
    }
    PMIX_DATA_ARRAY_CREATE(array, nsess + 1, PMIX_INFO);
    memcpy(array->array, iptr, (nsess + 1) * sizeof(pmix_info_t));
    free(iptr);
    PMIX_LOAD_KEY(info[3].key, PMIX_SESSION_INFO_ARRAY);
    info[3].value.type = PMIX_DATA_ARRAY;
    info[3].value.data.darray = array;

    PMIX_LOAD_NSPACE(ns, nsname);
    *rc = PMIx_server_register_nspace(ns, nprocs, info, 4, NULL, NULL);
    PMIX_INFO_FREE(info, 4);
    free(nodemap);
    free(procmap);
    if (!registered(*rc)) {
        return NULL;
    }
    peer = mkgdspeer(nsname, nprocs, mod);
    *reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(*rc, peer, *reply);
    return peer;
}

/* A host that never calls PMIx_server_register_session must still be
 * able to update a session, because that API is new and hosts will take
 * a long time to adopt it. Such a host describes a session only through
 * the PMIX_SESSION_INFO_ARRAY in each job registration - so a second
 * job carrying a CHANGED array has to take effect, while one carrying
 * the same array must cost nothing.
 */
static void test_session_update_via_job(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t sess[1];
    pmix_peer_t *p1, *p2, *p3;
    pmix_buffer_t *r1, *r2, *r3;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    uint32_t univ = 12, grown = 96, got = 0;
    const uint32_t sid = 5150;

    fprintf(stdout, "\n-- session update through a job registration --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    /* first job describes the session */
    PMIX_INFO_LOAD(&sess[0], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    p1 = register_job_with_session_info("gds-sjob-a", sid, sess, 1,
                                        mod, &r1, &rc);
    PMIX_INFO_DESTRUCT(&sess[0]);
    if (NULL == p1 || PMIX_SUCCESS != rc) {
        report("a job describes its session", false);
        return;
    }
    report("a job describes its session", true);
    PMIX_RELEASE(r1);

    /* a second job restating the SAME description changes nothing */
    PMIX_INFO_LOAD(&sess[0], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    p2 = register_job_with_session_info("gds-sjob-b", sid, sess, 1,
                                        mod, &r2, &rc);
    PMIX_INFO_DESTRUCT(&sess[0]);
    report("a second job restating the same description registers",
           NULL != p2 && PMIX_SUCCESS == rc);
    if (NULL != p2) {
        PMIX_RELEASE(r2);
    }

    /* a third job says the session has GROWN - this is the case a host
     * that never adopts register_session depends on */
    PMIX_INFO_LOAD(&sess[0], PMIX_UNIV_SIZE, &grown, PMIX_UINT32);
    p3 = register_job_with_session_info("gds-sjob-c", sid, sess, 1,
                                        mod, &r3, &rc);
    PMIX_INFO_DESTRUCT(&sess[0]);
    if (NULL == p3 || PMIX_SUCCESS != rc) {
        report("a job carrying a changed description registers", false);
        return;
    }
    report("a job carrying a changed description registers", true);
    PMIX_RELEASE(r3);

    /* every job in the session now sees the new value, including the
     * one that was registered before the change */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sjob-a", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = PMIX_UNIV_SIZE;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, p1, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        PMIx_Value_get_number(kv->value, &got, PMIX_UINT32);
    }
    report("a job registration can update a session", grown == got);
    if (grown != got) {
        fprintf(stdout, "        (expected %u, got %u)\n",
                (unsigned) grown, (unsigned) got);
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    PMIx_server_deregister_session(sid, NULL, NULL);
    PMIX_GDS_DEL_NSPACE(rc, "gds-sjob-a");
    PMIX_GDS_DEL_NSPACE(rc, "gds-sjob-b");
    PMIX_GDS_DEL_NSPACE(rc, "gds-sjob-c");
    PMIX_RELEASE(p1);
    if (NULL != p2) {
        PMIX_RELEASE(p2);
    }
    PMIX_RELEASE(p3);
}

/* Read PMIX_UNIV_SIZE for a job through its peer, the get qualified by
 * PMIX_SESSION_ID = *sid when sid is given. Returns the fetch status;
 * the value is in *out only when that is PMIX_SUCCESS with one result */
static pmix_status_t fetch_univ(pmix_peer_t *peer, const char *nsname, const uint32_t *sid,
                                uint32_t *out)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t qual;
    pmix_kval_t *kv;
    pmix_status_t rc;

    *out = 0;
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nsname, PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = PMIX_UNIV_SIZE;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    if (NULL != sid) {
        PMIX_INFO_LOAD(&qual, PMIX_SESSION_ID, sid, PMIX_UINT32);
        PMIX_INFO_SET_QUALIFIER(&qual);
        cb.info = &qual;
        cb.ninfo = 1;
    }
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc) {
        if (1 == pmix_list_get_size(&cb.kvs)) {
            kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
            rc = PMIx_Value_get_number(kv->value, out, PMIX_UINT32);
        } else {
            rc = PMIX_ERROR;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    if (NULL != sid) {
        PMIX_INFO_DESTRUCT(&qual);
    }
    return rc;
}

/* report a PMIX_UNIV_SIZE read against what it should have answered */
static void check_univ(const char *what, pmix_status_t rc, uint32_t got, uint32_t want)
{
    report(what, PMIX_SUCCESS == rc && want == got);
    if (PMIX_SUCCESS != rc || want != got) {
        fprintf(stdout, "        (%s, %u - expected %u)\n", PMIx_Error_string(rc),
                (unsigned) got, (unsigned) want);
    }
}

/* A get qualified by a session reads that session and changes nothing.
 * PMIX_SESSION_ID on a get names the session the value is to come from;
 * the job stays in its own session.
 *
 * Two named sessions with distinct sizes, a job in the first and a job
 * of no session. A get for each job naming the second session answers
 * the second session's size; afterwards an unqualified get for each
 * still answers from the job's own session. Naming UINT32_MAX names no
 * session, so it answers from the job's own.
 *
 * Through whichever module is assigned, as the session cases above. */
static void test_session_qualified_get(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t sinfo[1], *info;
    pmix_peer_t *pa = NULL, *pb = NULL, *pc = NULL;
    pmix_buffer_t *reply;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t size1 = 13, size2 = 27, size0 = 41, got = 0, base = 0, nprocs = 2;
    const uint32_t sid1 = 7301, sid2 = 7302, nosid = UINT32_MAX;
    char *nodemap, *procmap;

    fprintf(stdout, "\n-- a session-qualified get --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    PMIX_INFO_LOAD(&sinfo[0], PMIX_UNIV_SIZE, &size1, PMIX_UINT32);
    rc = PMIx_server_register_session(sid1, sinfo, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&sinfo[0]);
    PMIX_INFO_LOAD(&sinfo[0], PMIX_UNIV_SIZE, &size2, PMIX_UINT32);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_server_register_session(sid2, sinfo, 1, NULL, NULL);
    }
    PMIX_INFO_DESTRUCT(&sinfo[0]);
    report("two sessions of different sizes register", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        return;
    }

    /* a job in each - the second's gives its session a segment where
     * the module keeps one */
    pa = register_session_job("gds-sq-a", sid1, mod, &reply, &rc);
    if (NULL != pa) {
        PMIX_RELEASE(reply);
    }
    if (NULL != pa && PMIX_SUCCESS == rc) {
        pb = register_session_job("gds-sq-b", sid2, mod, &reply, &rc);
        if (NULL != pb) {
            PMIX_RELEASE(reply);
        }
    }
    /* and a job that names no session, carrying a session-level value
     * of its own, which it holds alone */
    if (NULL != pb && PMIX_SUCCESS == rc) {
        nodemap = strdup(pmix_globals.hostname);
        procmap = strdup("0-1");
        PMIX_INFO_CREATE(info, 4);
        PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
        PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
        PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
        PMIX_INFO_LOAD(&info[3], PMIX_UNIV_SIZE, &size0, PMIX_UINT32);
        PMIX_LOAD_NSPACE(ns, "gds-sq-c");
        rc = PMIx_server_register_nspace(ns, nprocs, info, 4, NULL, NULL);
        PMIX_INFO_FREE(info, 4);
        free(nodemap);
        free(procmap);
        if (registered(rc)) {
            pc = mkgdspeer("gds-sq-c", nprocs, mod);
            reply = PMIX_NEW(pmix_buffer_t);
            PMIX_GDS_REGISTER_JOB_INFO(rc, pc, reply);
            PMIX_RELEASE(reply);
        }
    }
    report("a job in each session, and one of no session, register",
           NULL != pc && PMIX_SUCCESS == rc);
    if (NULL == pc || PMIX_SUCCESS != rc) {
        goto done;
    }

    /* the job in the first session */
    rc = fetch_univ(pa, "gds-sq-a", NULL, &got);
    check_univ("a job's unqualified get answers from its session", rc, got, size1);
    rc = fetch_univ(pa, "gds-sq-a", &sid2, &got);
    check_univ("a get for it naming another session answers from that session", rc, got,
               size2);
    rc = fetch_univ(pa, "gds-sq-a", NULL, &got);
    check_univ("...and the job is still in its own session afterwards", rc, got, size1);
    rc = fetch_univ(pa, "gds-sq-a", &nosid, &got);
    check_univ("a get naming UINT32_MAX answers from the job's own session", rc, got, size1);

    /* the job of no session: it answers its own value */
    rc = fetch_univ(pc, "gds-sq-c", NULL, &base);
    report("a job of no session answers its own value",
           PMIX_SUCCESS == rc && size0 == base);
    if (PMIX_SUCCESS != rc || size0 != base) {
        fprintf(stdout, "        (%s, %u)\n", PMIx_Error_string(rc), (unsigned) base);
        goto done;
    }
    rc = fetch_univ(pc, "gds-sq-c", &sid2, &got);
    check_univ("a get for it naming a session answers from that session", rc, got, size2);
    rc = fetch_univ(pc, "gds-sq-c", NULL, &got);
    check_univ("...and the job is not moved into it: it still answers its own",
               rc, got, base);
    rc = fetch_univ(pc, "gds-sq-c", &nosid, &got);
    check_univ("...as does a get for it naming UINT32_MAX", rc, got, base);

done:
    PMIx_server_deregister_session(sid1, NULL, NULL);
    PMIx_server_deregister_session(sid2, NULL, NULL);
    if (NULL != pa) {
        PMIX_GDS_DEL_NSPACE(rc, "gds-sq-a");
        PMIX_RELEASE(pa);
    }
    if (NULL != pb) {
        PMIX_GDS_DEL_NSPACE(rc, "gds-sq-b");
        PMIX_RELEASE(pb);
    }
    if (NULL != pc) {
        PMIX_GDS_DEL_NSPACE(rc, "gds-sq-c");
        PMIX_RELEASE(pc);
    }
}

/* Register a job of two procs on this node with the extra entries given,
 * and a peer of it on "mod". NULL if either fails */
static pmix_peer_t *register_job_with(const char *nsname, pmix_info_t *extra, size_t nextra,
                                      pmix_gds_base_module_t *mod)
{
    pmix_info_t *info;
    pmix_buffer_t *reply;
    pmix_peer_t *peer = NULL;
    pmix_nspace_t ns;
    pmix_status_t rc;
    uint32_t nprocs = 2;
    size_t n;

    PMIX_INFO_CREATE(info, 3 + nextra);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, pmix_globals.hostname, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, "0-1", PMIX_STRING);
    for (n = 0; n < nextra; n++) {
        PMIX_INFO_XFER(&info[3 + n], &extra[n]);
    }
    PMIX_LOAD_NSPACE(ns, nsname);
    rc = PMIx_server_register_nspace(ns, nprocs, info, 3 + nextra, NULL, NULL);
    PMIX_INFO_FREE(info, 3 + nextra);
    if (registered(rc)) {
        peer = mkgdspeer(nsname, nprocs, mod);
        reply = PMIX_NEW(pmix_buffer_t);
        PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
        PMIX_RELEASE(reply);
        if (PMIX_SUCCESS != rc) {
            PMIX_GDS_DEL_NSPACE(rc, nsname);
            PMIX_RELEASE(peer);
            peer = NULL;
        }
    }
    return peer;
}

/* A job whose description names no session holds its session values
 * alone. UINT32_MAX is not a session: it says none was named, so two
 * such jobs share nothing, and each answers what it was given - in
 * gds/hash as in gds/shmem3, which always kept them apart.
 *
 * And a description that gives a session value before it names the
 * session puts the value in that session.
 *
 * Through whichever module is assigned, as the session cases above. */
static void test_session_unnamed(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t extra[2];
    pmix_peer_t *pa = NULL, *pb = NULL, *pc = NULL;
    pmix_status_t rc;
    uint32_t ua = 61, ub = 62, uc = 63, got = 0;
    const uint32_t sid = 7311;

    fprintf(stdout, "\n-- jobs that name no session --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    PMIX_INFO_LOAD(&extra[0], PMIX_UNIV_SIZE, &ua, PMIX_UINT32);
    pa = register_job_with("gds-un-a", extra, 1, mod);
    PMIX_INFO_DESTRUCT(&extra[0]);
    PMIX_INFO_LOAD(&extra[0], PMIX_UNIV_SIZE, &ub, PMIX_UINT32);
    pb = register_job_with("gds-un-b", extra, 1, mod);
    PMIX_INFO_DESTRUCT(&extra[0]);
    report("two jobs naming no session, each with its own universe, register",
           NULL != pa && NULL != pb);
    if (NULL != pa && NULL != pb) {
        rc = fetch_univ(pa, "gds-un-a", NULL, &got);
        check_univ("the first answers its own universe", rc, got, ua);
        rc = fetch_univ(pb, "gds-un-b", NULL, &got);
        check_univ("the second answers its own universe", rc, got, ub);
    }

    /* the value first, then the session it belongs to */
    PMIX_INFO_LOAD(&extra[0], PMIX_UNIV_SIZE, &uc, PMIX_UINT32);
    PMIX_INFO_LOAD(&extra[1], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    pc = register_job_with("gds-un-c", extra, 2, mod);
    PMIX_INFO_DESTRUCT(&extra[0]);
    PMIX_INFO_DESTRUCT(&extra[1]);
    report("a job giving its universe before naming its session registers", NULL != pc);
    if (NULL != pc) {
        rc = fetch_univ(pc, "gds-un-c", NULL, &got);
        check_univ("...and answers that universe", rc, got, uc);
        rc = fetch_univ(pc, "gds-un-c", &sid, &got);
        check_univ("...from the session it named", rc, got, uc);
    }

    PMIx_server_deregister_session(sid, NULL, NULL);
    if (NULL != pa) {
        PMIX_GDS_DEL_NSPACE(rc, "gds-un-a");
        PMIX_RELEASE(pa);
    }
    if (NULL != pb) {
        PMIX_GDS_DEL_NSPACE(rc, "gds-un-b");
        PMIX_RELEASE(pb);
    }
    if (NULL != pc) {
        PMIX_GDS_DEL_NSPACE(rc, "gds-un-c");
        PMIX_RELEASE(pc);
    }
}

/* A session's description changes under it.
 *
 * This is the case the whole session series exists for: a session's
 * resources are not fixed. PMIX_SESSION_EXTEND grows one "in terms of
 * time or resources", PMIX_SESSION_PREEMPT takes them back, a node goes
 * down - so PMIX_UNIV_SIZE, defined as "#slots in this session", is a
 * value a host restates.
 *
 * A published segment can never be rewritten - local clients have it
 * mapped - so an update is a NEW segment carrying only what changed,
 * published at the head of the session's chain. A read walks newest
 * first, so the restated key answers from the update and everything the
 * update did not mention still answers from the segments behind it.
 */
static void test_session_update(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t sinfo[2], upd[1];
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    uint32_t univ = 8, grown = 64;
    uint32_t got = 0;
    const uint32_t sid = 909;
    bool found_univ = false, found_max = false;

    fprintf(stdout, "\n-- session update --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    /* describe the session, then launch a job into it */
    PMIX_INFO_LOAD(&sinfo[0], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    /* A key from pmix_check_session_info()'s list, so that a KEYED get
     * routes to the session realm - PMIX_MAX_PROCS is stored on the
     * session but classified job-level, so asking for it by key never
     * reaches here. */
    PMIX_INFO_LOAD(&sinfo[1], PMIX_CLUSTER_ID, "gds-test-cluster",
                   PMIX_STRING);
    rc = PMIx_server_register_session(sid, sinfo, 2, NULL, NULL);
    report("a session registers", PMIX_SUCCESS == rc);

    peer = register_session_job("gds-sesupd", sid, mod, &reply, &rc);
    if (NULL == peer || PMIX_SUCCESS != rc) {
        report("a job launches into it", false);
        PMIX_INFO_DESTRUCT(&sinfo[0]);
        PMIX_INFO_DESTRUCT(&sinfo[1]);
        return;
    }
    report("a job launches into it", true);
    PMIX_RELEASE(reply);

    /* the session grows */
    PMIX_INFO_LOAD(&upd[0], PMIX_UNIV_SIZE, &grown, PMIX_UINT32);
    rc = PMIx_server_register_session(sid, upd, 1, NULL, NULL);
    report("the host restates the session's size", PMIX_SUCCESS == rc);

    /* the restated key answers with the NEW value */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesupd", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = PMIX_UNIV_SIZE;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        PMIx_Value_get_number(kv->value, &got, PMIX_UINT32);
    }
    report("the updated value is what a read returns", grown == got);
    if (grown != got) {
        fprintf(stdout, "        (expected %u, got %u)\n",
                (unsigned) grown, (unsigned) got);
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* a key the update did NOT mention still answers from behind it -
     * this is what says the update carried only what changed rather
     * than replacing the session wholesale */
    bool kept = false;
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesupd", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = PMIX_CLUSTER_ID;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        kept = (PMIX_STRING == kv->value->type &&
                NULL != kv->value->data.string &&
                0 == strcmp(kv->value->data.string, "gds-test-cluster"));
    }
    report("a key the update did not restate survives", kept);
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    /* the whole-session form reports each key ONCE, with the newest
     * value - the shadowed copy must not come back too */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-sesupd", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = NULL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc) {
        PMIX_LIST_FOREACH (kv, &cb.kvs, pmix_kval_t) {
            if (NULL == kv->key) {
                continue;
            }
            if (PMIX_CHECK_KEY(kv, PMIX_SESSION_INFO_ARRAY) &&
                PMIX_DATA_ARRAY == kv->value->type &&
                NULL != kv->value->data.darray) {
                pmix_info_t *ia =
                    (pmix_info_t *) kv->value->data.darray->array;
                size_t nia = kv->value->data.darray->size, u = 0, m = 0;
                for (size_t i = 0; i < nia; i++) {
                    if (PMIX_CHECK_KEY(&ia[i], PMIX_UNIV_SIZE)) {
                        u++;
                        PMIx_Value_get_number(&ia[i].value, &got,
                                              PMIX_UINT32);
                    }
                    else if (PMIX_CHECK_KEY(&ia[i], PMIX_CLUSTER_ID)) {
                        m++;
                    }
                }
                found_univ = (1 == u && grown == got);
                found_max = (1 == m);
            }
        }
    }
    report("the whole-session form reports the updated key once",
           found_univ);
    report("the whole-session form still carries the untouched key",
           found_max);
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    PMIx_server_deregister_session(sid, NULL, NULL);
    PMIX_GDS_DEL_NSPACE(rc, "gds-sesupd");
    PMIX_RELEASE(peer);
    PMIX_INFO_DESTRUCT(&sinfo[0]);
    PMIX_INFO_DESTRUCT(&sinfo[1]);
    PMIX_INFO_DESTRUCT(&upd[0]);
}

/* A host adds a resource after the job is already registered.
 *
 * PMIx_server_register_resources puts job-level data in a global cache
 * that is copied into a namespace's datastore ONCE, when that namespace
 * is first registered - so a call afterwards used to govern only the
 * namespaces registered later, and every job already running kept the
 * description it was given. The deletion half of that was fixed by
 * del_key and tombstones; this is the addition.
 *
 * The value is read back through the job's own peer, which is what says
 * it reached the namespace's datastore rather than only the cache.
 */
static void test_register_resources_after_nspace(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t res[1], *info;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    uint32_t nprocs = 2, added = 7, got = 0;
    char *nodemap, *procmap;

    fprintf(stdout, "\n-- resources added after registration --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0-1");
    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, "gds-lateres");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("a job registers", false);
        return;
    }
    report("a job registers", true);

    /* build its segments, as a first client connecting would */
    peer = mkgdspeer("gds-lateres", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("its job data is published", PMIX_SUCCESS == rc);

    /* now the host adds a resource - AFTER the namespace exists */
    PMIX_INFO_LOAD(&res[0], "gds.test.lateres", &added, PMIX_UINT32);
    rc = PMIx_server_register_resources(res, 1, NULL, NULL);
    report("a resource registers after the job", PMIX_SUCCESS == rc ||
           PMIX_OPERATION_SUCCEEDED == rc);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-lateres", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = "gds.test.lateres";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        PMIx_Value_get_number(kv->value, &got, PMIX_UINT32);
    }
    report("it reaches a namespace that was already registered",
           added == got);
    if (added != got) {
        fprintf(stdout, "        (expected %u, got %u; fetch %s)\n",
                (unsigned) added, (unsigned) got, PMIx_Error_string(rc));
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    PMIx_server_deregister_resources(res, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&res[0]);
    PMIX_GDS_DEL_NSPACE(rc, "gds-lateres");
    PMIX_RELEASE(peer);
}

/* A qualified deregistration prunes an entry rather than removing it.
 *
 * PMIx_server_deregister_resources with a data-array qualifier can ask
 * for PART of a value to go - "this key, on that node, and only these
 * elements of it". The entry survives, pruned. Every namespace already
 * holding it holds the UNPRUNED value, and until there was an update
 * push there was nothing correct to do about that: a deletion would
 * take from the namespace more than the host asked to remove, so the
 * arm did nothing and docs/todo.rst recorded it.
 *
 * The right propagation is the pruned value itself, which is an
 * ordinary addition - a store replaces by key, and gds/shmem3 publishes
 * a segment shadowing what it replaces.
 */
static void test_qualified_deregistration(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t res[1], *elems, *qual, *quald;
    pmix_data_array_t *array, *qarray;
    pmix_info_t *info;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    uint32_t nprocs = 2, keepv = 11, dropv = 22;
    size_t nleft = 0;
    bool kept = false, dropped = false;
    char *nodemap, *procmap;

    fprintf(stdout, "\n-- qualified deregistration --\n");

    mod = pmix_gds_base_assign_module(NULL, 0);
    if (NULL == mod) {
        fprintf(stdout, "    SKIP  no gds module available\n");
        return;
    }

    /* A node-scoped entry with two describable elements. The node
     * identifier selects the entry; the second qualifier selects one
     * element inside it. */
    PMIX_INFO_CREATE(elems, 3);
    PMIX_INFO_LOAD(&elems[0], PMIX_HOSTNAME, pmix_globals.hostname,
                   PMIX_STRING);
    PMIX_INFO_LOAD(&elems[1], "gds.test.keep", &keepv, PMIX_UINT32);
    PMIX_INFO_LOAD(&elems[2], "gds.test.drop", &dropv, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(array, 3, PMIX_INFO);
    memcpy(array->array, elems, 3 * sizeof(pmix_info_t));
    free(elems);
    PMIX_INFO_CONSTRUCT(&res[0]);
    PMIX_LOAD_KEY(res[0].key, "gds.test.qual");
    res[0].value.type = PMIX_DATA_ARRAY;
    res[0].value.data.darray = array;

    rc = PMIx_server_register_resources(res, 1, NULL, NULL);
    report("a node-scoped resource registers",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);

    /* register a job AFTER, so it gets the entry from the cache */
    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0-1");
    PMIX_INFO_CREATE(info, 3);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_LOAD_NSPACE(ns, "gds-qualdereg");
    rc = PMIx_server_register_nspace(ns, nprocs, info, 3, NULL, NULL);
    PMIX_INFO_FREE(info, 3);
    free(nodemap);
    free(procmap);
    if (!registered(rc)) {
        report("a job registers into it", false);
        PMIX_INFO_DESTRUCT(&res[0]);
        return;
    }
    report("a job registers into it", true);

    peer = mkgdspeer("gds-qualdereg", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);

    /* now prune ONE element out of it */
    PMIX_INFO_CREATE(qual, 2);
    PMIX_INFO_LOAD(&qual[0], PMIX_HOSTNAME, pmix_globals.hostname,
                   PMIX_STRING);
    PMIX_INFO_LOAD(&qual[1], "gds.test.drop", &dropv, PMIX_UINT32);
    PMIX_DATA_ARRAY_CREATE(qarray, 2, PMIX_INFO);
    memcpy(qarray->array, qual, 2 * sizeof(pmix_info_t));
    free(qual);
    PMIX_INFO_CREATE(quald, 1);
    PMIX_LOAD_KEY(quald[0].key, "gds.test.qual");
    quald[0].value.type = PMIX_DATA_ARRAY;
    quald[0].value.data.darray = qarray;

    rc = PMIx_server_deregister_resources(quald, 1, NULL, NULL);
    report("a qualified deregistration is accepted",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);

    /* the job must now see the PRUNED value: the kept element still
     * there, the dropped one gone */
    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-qualdereg", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = "gds.test.qual";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 0 < pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_DATA_ARRAY == kv->value->type &&
            NULL != kv->value->data.darray) {
            pmix_info_t *got = (pmix_info_t *) kv->value->data.darray->array;
            nleft = kv->value->data.darray->size;
            for (size_t i = 0; i < nleft; i++) {
                if (PMIX_CHECK_KEY(&got[i], "gds.test.keep")) {
                    kept = true;
                }
                if (PMIX_CHECK_KEY(&got[i], "gds.test.drop")) {
                    dropped = true;
                }
            }
        }
    }
    report("the pruned entry reaches the job: kept element survives", kept);
    report("the pruned entry reaches the job: dropped element is gone",
           !dropped);
    if (!kept || dropped) {
        fprintf(stdout, "        (fetch %s, %zu elements, kept=%d dropped=%d)\n",
                PMIx_Error_string(rc), nleft, (int) kept, (int) dropped);
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

    PMIX_INFO_FREE(quald, 1);
    PMIX_INFO_DESTRUCT(&res[0]);
    PMIX_GDS_DEL_NSPACE(rc, "gds-qualdereg");
    PMIX_RELEASE(peer);
}

/* ------------------------------------------------------------------ */
/* shmem3 job and session segments larger than their estimates          */
/* ------------------------------------------------------------------ */

#define OUTGROW_NSPACE  "gds-outgrow"
#define OUTGROW_NSPACE2 "gds-outgrow-session"
#define OUTGROW_SID     31
#define OUTGROW_SID2    32
#define OUTGROW_NSPACE3 "gds-outgrow-merged"
#define OUTGROW_SID3    35
/* Enough nested entries to overflow each first estimate. An info is
 * over 500 bytes in a segment - its key field is 512 - but about 15
 * packed, and the estimates are taken from the packed size. */
#define OUTGROW_SMALL   "gds.test.outgrow.small"
#define OUTGROW_SMALL_VALUE 7u
#define OUTGROW_N       4000

/* An array of OUTGROW_N infos, "k<n>" = n, as a value. */
static void outgrow_load(pmix_info_t *info, const char *key)
{
    pmix_data_array_t *da;
    pmix_info_t *ia;
    char k[16];

    PMIX_DATA_ARRAY_CREATE(da, OUTGROW_N, PMIX_INFO);
    ia = (pmix_info_t *) da->array;
    for (uint32_t n = 0; n < OUTGROW_N; n++) {
        snprintf(k, sizeof(k), "k%u", (unsigned) n);
        PMIX_INFO_LOAD(&ia[n], k, &n, PMIX_UINT32);
    }
    PMIX_INFO_CONSTRUCT(info);
    PMIX_LOAD_KEY(info->key, key);
    info->value.type = PMIX_DATA_ARRAY;
    info->value.data.darray = da;
}

/* Read key back through the peer's module, from the session's segment
 * when sid is given, and check every entry. */
static bool outgrow_reads_back(pmix_peer_t *peer, const char *nsname, const char *key,
                               const uint32_t *sid)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t qual[2];
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool flag = true;
    const pmix_data_array_t *da;
    const pmix_info_t *ia;
    bool ok = false;
    char k[16];

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nsname, PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    if (NULL != sid) {
        /* PMIX_SESSION_INFO selects the session's realm; PMIX_SESSION_ID
         * names the session */
        PMIX_INFO_LOAD(&qual[0], PMIX_SESSION_INFO, &flag, PMIX_BOOL);
        PMIX_INFO_LOAD(&qual[1], PMIX_SESSION_ID, sid, PMIX_UINT32);
        PMIX_INFO_SET_QUALIFIER(&qual[1]);
        cb.info = qual;
        cb.ninfo = 2;
    }
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_DATA_ARRAY == kv->value->type &&
            NULL != (da = kv->value->data.darray) && PMIX_INFO == da->type &&
            OUTGROW_N == da->size) {
            ia = (const pmix_info_t *) da->array;
            ok = true;
            for (uint32_t n = 0; ok && n < OUTGROW_N; n++) {
                snprintf(k, sizeof(k), "k%u", (unsigned) n);
                ok = PMIX_CHECK_KEY(&ia[n], k) && PMIX_UINT32 == ia[n].value.type &&
                     n == ia[n].value.data.uint32;
            }
        }
    }
    if (!ok) {
        fprintf(stdout, "        (fetch of %s: %s, %zu values)\n", key,
                PMIx_Error_string(rc), pmix_list_get_size(&cb.kvs));
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    if (NULL != sid) {
        PMIX_INFO_DESTRUCT(&qual[0]);
        PMIX_INFO_DESTRUCT(&qual[1]);
    }
    return ok;
}

/* OUTGROW_SMALL, read from session sid's segment. */
static bool outgrow_small_reads_back(pmix_peer_t *peer, const char *nsname, uint32_t sid)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t qual[2];
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool flag = true, ok = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nsname, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&qual[0], PMIX_SESSION_INFO, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&qual[1], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_SET_QUALIFIER(&qual[1]);
    cb.proc = &proc;
    cb.key = (char *) OUTGROW_SMALL;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.info = qual;
    cb.ninfo = 2;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        ok = NULL != kv->value && PMIX_UINT32 == kv->value->type &&
             OUTGROW_SMALL_VALUE == kv->value->data.uint32;
    }
    if (!ok) {
        fprintf(stdout, "        (fetch of %s: %s, %zu values)\n", OUTGROW_SMALL,
                PMIx_Error_string(rc), pmix_list_get_size(&cb.kvs));
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&qual[0]);
    PMIX_INFO_DESTRUCT(&qual[1]);
    return ok;
}

/* How many lines the gds framework wrote to "log" since "from" that
 * contain "needle". */
static int count_in_log(FILE *log, long from, const char *needle)
{
    char line[1024];
    int n = 0;

    fflush(stderr);
    fseek(log, from, SEEK_SET);
    while (NULL != fgets(line, sizeof(line), log)) {
        if (NULL != strstr(line, needle)) {
            n++;
        }
    }
    fseek(log, 0, SEEK_END);
    return n;
}

/* Register a one-process job in session sid whose job data (jobkey) or
 * session data (seskey) carries an oversized value, and have its
 * segments built. The registration's own build must have been redone
 * because the named segment ("job segment" or "session segment") was
 * full, and the value must read back. Returns the peer, or NULL.
 *
 * When the job data is the big one, the caller has registered the
 * session beforehand with a small key of its own (OUTGROW_SMALL). The
 * first attempt writes that description into its session segment
 * before the job's segment fills, and marks the session described. A
 * rebuild that kept that mark would leave the description out of the
 * new session segment, so the small key would not read back from it. */
static pmix_peer_t *outgrow_register(pmix_gds_base_module_t *mod, FILE *log, const char *nsname,
                                     uint32_t sid, const char *jobkey, const char *seskey,
                                     const char *full)
{
    pmix_info_t reg[5];
    pmix_data_array_t *sarr;
    pmix_info_t *sinfo;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    uint32_t nprocs = 1;
    char *nodemap, *procmap;
    char needle[128], what[128];
    long mark;
    int n = 0;

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0");
    PMIX_INFO_LOAD(&reg[n++], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&reg[n++], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&reg[n++], PMIX_PROC_MAP, procmap, PMIX_STRING);
    if (NULL != jobkey) {
        outgrow_load(&reg[n++], jobkey);
    }
    PMIX_DATA_ARRAY_CREATE(sarr, (NULL == seskey) ? 1 : 2, PMIX_INFO);
    sinfo = (pmix_info_t *) sarr->array;
    PMIX_INFO_LOAD(&sinfo[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    if (NULL != seskey) {
        outgrow_load(&sinfo[1], seskey);
    }
    PMIX_INFO_CONSTRUCT(&reg[n]);
    PMIX_LOAD_KEY(reg[n].key, PMIX_SESSION_INFO_ARRAY);
    reg[n].value.type = PMIX_DATA_ARRAY;
    reg[n].value.data.darray = sarr;
    n++;
    PMIX_LOAD_NSPACE(ns, nsname);
    rc = PMIx_server_register_nspace(ns, nprocs, reg, n, NULL, NULL);
    for (int m = 0; m < n; m++) {
        PMIX_INFO_DESTRUCT(&reg[m]);
    }
    free(nodemap);
    free(procmap);
    snprintf(what, sizeof(what), "a job whose %s data outgrows the estimate registers",
             (NULL != jobkey) ? "job" : "session");
    report(what, registered(rc));
    if (!registered(rc)) {
        return NULL;
    }

    /* its segments are built here, on the first peer to ask */
    mark = ftell(log);
    peer = mkgdspeer(nsname, nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("...its job and session segments build", PMIX_SUCCESS == rc);
    snprintf(needle, sizeof(needle), "job data for namespace=%s needs more than", nsname);
    report("...after building them again larger", 0 < count_in_log(log, mark, needle));
    report("...without reporting an error", 0 == count_in_log(log, mark, "PMIX ERROR"));
    snprintf(needle, sizeof(needle), "%s full: yes", full);
    snprintf(what, sizeof(what), "...because the %s was full", full);
    report(what, 0 < count_in_log(log, mark, needle));
    report("...and the value reads back whole",
           outgrow_reads_back(peer, nsname, (NULL != jobkey) ? jobkey : seskey,
                              (NULL != jobkey) ? NULL : &sid));
    if (NULL != jobkey) {
        report("...and the session's description is in the rebuilt session segment",
               outgrow_small_reads_back(peer, nsname, sid));
    }
    return peer;
}

/* Send the gds framework's output, at verbosity 2, to a temporary file
 * that a case can search. Returns the file, or NULL (and the case
 * skips) when it cannot. *saved_out and *saved_err keep what to put
 * back - see outgrow_capture_end(). */
static FILE *outgrow_capture_begin(int *saved_out, int *saved_err)
{
    FILE *log = tmpfile();
    int errfd = (NULL == log) ? -1 : dup(STDERR_FILENO);

    if (0 > errfd || 0 > dup2(fileno(log), STDERR_FILENO)) {
        if (0 <= errfd) {
            close(errfd);
        }
        if (NULL != log) {
            fclose(log);
        }
        return NULL;
    }
    *saved_err = errfd;
    *saved_out = pmix_gds_base_framework.framework_output;
    pmix_gds_base_framework.framework_output = pmix_output_open(NULL);
    pmix_output_set_verbosity(pmix_gds_base_framework.framework_output, 2);
    return log;
}

/* Undo outgrow_capture_begin(). If any case failed since "failed_before",
 * the captured output - the store's own error reports among it - is
 * copied to stdout, where the failure can be read. */
static void outgrow_capture_end(FILE *log, int saved_out, int saved_err, int failed_before)
{
    char line[1024];

    pmix_output_close(pmix_gds_base_framework.framework_output);
    pmix_gds_base_framework.framework_output = saved_out;
    fflush(stderr);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);
    if (nfail != failed_before) {
        fprintf(stdout, "        (gds output for the failed case follows)\n");
        rewind(log);
        while (NULL != fgets(line, sizeof(line), log)) {
            fprintf(stdout, "        | %s", line);
        }
    }
    fclose(log);
}

/* A job's registration, an addition to its data and an update to its
 * session, each larger than the segment estimated for it, all store and
 * read back.
 *
 * The job and session segments are sized from the packed size of what
 * they will hold, and an array of info expands about 35 times on the way
 * in. Each of these used to run the allocator off the end of its segment,
 * which ended the server. Now each build is given back and done again at
 * twice the size, as a modex already was. The server's verbose output
 * says when a build is redone, and for a registration which segment was
 * full; each case checks that its own was, so that a later change to an
 * estimate cannot make the case pass without reaching the path it is
 * here for. A build that is done again has not failed, so none of them
 * may print an error.
 *
 * The registration is checked twice, once with the job's segment the one
 * to overflow and once with the session's: the two are built from one
 * estimate, so the larger of the two values decides which fills first.
 * The first has its session registered beforehand, so that what the
 * session said must survive the rebuild - see outgrow_register().
 */
static void test_shmem3_job_outgrows_estimate(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir, upd, small;
    pmix_nspace_t ns, ns2, ns3;
    pmix_peer_t *peer = NULL, *peer2 = NULL, *peer3 = NULL;
    pmix_status_t rc;
    uint32_t sid = OUTGROW_SID, smallval = OUTGROW_SMALL_VALUE;
    char needle[128];
    FILE *log;
    int saved_out, saved_err, failed_before = nfail;
    long mark;

    fprintf(stdout, "\n-- shmem3 job and session segments larger than their estimates --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    /* the framework's output stream is closed at verbosity 0 */
    log = outgrow_capture_begin(&saved_out, &saved_err);
    if (NULL == log) {
        fprintf(stdout, "    SKIP  cannot capture the gds output\n");
        return;
    }

    PMIX_LOAD_NSPACE(ns, OUTGROW_NSPACE);
    PMIX_LOAD_NSPACE(ns2, OUTGROW_NSPACE2);
    PMIX_LOAD_NSPACE(ns3, OUTGROW_NSPACE3);
    PMIX_INFO_LOAD(&small, OUTGROW_SMALL, &smallval, PMIX_UINT32);
    rc = PMIx_server_register_session(OUTGROW_SID, &small, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&small);
    report("a session registers ahead of its first job", PMIX_SUCCESS == rc);
    peer = outgrow_register(mod, log, OUTGROW_NSPACE, OUTGROW_SID, "gds.test.outgrow.job",
                            NULL, "job segment");
    peer2 = outgrow_register(mod, log, OUTGROW_NSPACE2, OUTGROW_SID2, NULL,
                             "gds.test.outgrow.session", "session segment");
    /* registered first, with the big value in the first job's own session
     * array: the build writes them merged, and that fills the session
     * segment */
    PMIX_INFO_LOAD(&small, OUTGROW_SMALL, &smallval, PMIX_UINT32);
    rc = PMIx_server_register_session(OUTGROW_SID3, &small, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&small);
    report("a session registers ahead of a first job that adds to it", PMIX_SUCCESS == rc);
    peer3 = outgrow_register(mod, log, OUTGROW_NSPACE3, OUTGROW_SID3, NULL,
                             "gds.test.outgrow.merged", "session segment");
    if (NULL != peer3) {
        report("...and what the host registered reads back too",
               outgrow_small_reads_back(peer3, OUTGROW_NSPACE3, OUTGROW_SID3));
    }
    if (NULL == peer) {
        goto restore;
    }

    /* an addition to the running job's data */
    mark = ftell(log);
    outgrow_load(&upd, "gds.test.outgrow.added");
    rc = PMIx_server_register_nspace(ns, -1, &upd, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&upd);
    report("an addition that outgrows the estimate stores", registered(rc));
    snprintf(needle, sizeof(needle), "job data addition for namespace=%s needs more than",
             OUTGROW_NSPACE);
    report("...after building it again larger", 0 < count_in_log(log, mark, needle));
    report("...without reporting an error", 0 == count_in_log(log, mark, "PMIX ERROR"));
    report("...and reads back whole",
           outgrow_reads_back(peer, OUTGROW_NSPACE, "gds.test.outgrow.added", NULL));

    /* an update to the session */
    mark = ftell(log);
    outgrow_load(&upd, "gds.test.outgrow.sesupd");
    rc = PMIx_server_register_session(sid, &upd, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&upd);
    report("a session update that outgrows the estimate stores", PMIX_SUCCESS == rc);
    snprintf(needle, sizeof(needle), "session %u update needs more than", (unsigned) sid);
    report("...after building it again larger", 0 < count_in_log(log, mark, needle));
    report("...without reporting an error", 0 == count_in_log(log, mark, "PMIX ERROR"));
    report("...and reads back whole",
           outgrow_reads_back(peer, OUTGROW_NSPACE, "gds.test.outgrow.sesupd", &sid));

restore:
    outgrow_capture_end(log, saved_out, saved_err, failed_before);
    if (NULL != peer) {
        PMIX_RELEASE(peer);
    }
    if (NULL != peer2) {
        PMIX_RELEASE(peer2);
    }
    if (NULL != peer3) {
        PMIX_RELEASE(peer3);
    }
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIx_server_deregister_nspace(ns2, NULL, NULL);
    PMIx_server_deregister_nspace(ns3, NULL, NULL);
    PMIx_server_deregister_session(OUTGROW_SID, NULL, NULL);
    PMIx_server_deregister_session(OUTGROW_SID2, NULL, NULL);
    PMIx_server_deregister_session(OUTGROW_SID3, NULL, NULL);
}

/* The descriptor number one past the n-th lowest free one: as a limit on
 * descriptors, it leaves exactly n of them to open. -1 if there are not
 * n free below 65536. */
static int nth_free_fd_limit(int n)
{
    for (int fd = 0; fd < 65536; fd++) {
        if (-1 == fcntl(fd, F_GETFD) && EBADF == errno) {
            if (0 == --n) {
                return fd + 1;
            }
        }
    }
    return -1;
}

/* A registration whose segments cannot all be created gives back what
 * it built, keeps the job, and builds the job data when the next client
 * asks.
 *
 * Creating a registration's segments used to drop the job's tracker when
 * a create failed. Once a registration that runs out of room is built
 * again, that left the rebuild running on a job that had just been
 * freed. And a failed build left its segment attached in the build slot,
 * where it refused every later create.
 *
 * Each segment takes two descriptors (its memfd and a read-only reopen),
 * and a session segment, which is never placed in the job's arena, takes
 * a third to read the address map for a hole. So the case runs twice:
 * with two descriptors left the session segment cannot be created, and
 * with four it is created but cannot be placed - the failure that used to
 * drop the tracker. Once the limit is put back, the next request has to
 * build both segments, on the same job, and the job's value has to read
 * back out of them. */
static void test_shmem3_registration_create_fails(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir, reg[5];
    pmix_data_array_t *sarr;
    pmix_info_t *sinfo;
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    struct rlimit saved, low;
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    uint32_t nprocs = 1, sid = 33, value = 42;
    char *nodemap, *procmap;
    int limit;

    fprintf(stdout, "\n-- shmem3 registration whose segment cannot be created --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0");
    PMIX_INFO_LOAD(&reg[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&reg[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&reg[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_INFO_LOAD(&reg[3], "gds.test.createfail", &value, PMIX_UINT32);
    /* the first job of its session, so its registration builds the
     * session's segment too */
    PMIX_DATA_ARRAY_CREATE(sarr, 1, PMIX_INFO);
    sinfo = (pmix_info_t *) sarr->array;
    PMIX_INFO_LOAD(&sinfo[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_CONSTRUCT(&reg[4]);
    PMIX_LOAD_KEY(reg[4].key, PMIX_SESSION_INFO_ARRAY);
    reg[4].value.type = PMIX_DATA_ARRAY;
    reg[4].value.data.darray = sarr;
    PMIX_LOAD_NSPACE(ns, "gds-createfail");
    rc = PMIx_server_register_nspace(ns, nprocs, reg, 5, NULL, NULL);
    for (int n = 0; n < 5; n++) {
        PMIX_INFO_DESTRUCT(&reg[n]);
    }
    free(nodemap);
    free(procmap);
    report("a job in a new session registers", registered(rc));
    if (!registered(rc)) {
        PMIx_server_deregister_session(sid, NULL, NULL);
        return;
    }
    peer = mkgdspeer("gds-createfail", nprocs, mod);

    for (int nfree = 2; nfree <= 4; nfree += 2) {
        limit = nth_free_fd_limit(nfree);
        if (0 > limit || 0 != getrlimit(RLIMIT_NOFILE, &saved) ||
            (RLIM_INFINITY != saved.rlim_cur && (rlim_t) limit > saved.rlim_cur)) {
            fprintf(stdout, "    SKIP  cannot place a descriptor limit\n");
            goto out;
        }
        low = saved;
        low.rlim_cur = (rlim_t) limit;
        if (0 != setrlimit(RLIMIT_NOFILE, &low)) {
            fprintf(stdout, "    SKIP  cannot lower the descriptor limit\n");
            goto out;
        }
        reply = PMIX_NEW(pmix_buffer_t);
        PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
        PMIX_RELEASE(reply);
        (void) setrlimit(RLIMIT_NOFILE, &saved);
        report((2 == nfree) ? "a registration whose session segment cannot be created fails"
                            : "a registration whose session segment cannot be placed fails",
               PMIX_SUCCESS != rc);
    }

    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("...and the next request builds the job data", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "        (register_job_info: %s)\n", PMIx_Error_string(rc));
    }

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, "gds-createfail", PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = (char *) "gds.test.createfail";
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    kv = (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs))
             ? (pmix_kval_t *) pmix_list_get_first(&cb.kvs)
             : NULL;
    report("...whose value reads back out of its segment",
           NULL != kv && NULL != kv->value && PMIX_UINT32 == kv->value->type &&
               value == kv->value->data.uint32);
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);

out:
    PMIX_RELEASE(peer);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIx_server_deregister_session(sid, NULL, NULL);
}

/* A uint32 that session sid holds under key, read through peer's module.
 * False if it holds none, or not a uint32. */
static bool session_uint32(pmix_peer_t *peer, const char *nsname, uint32_t sid,
                           const char *key, uint32_t *out)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t qual[2];
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool flag = true, ok = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nsname, PMIX_RANK_WILDCARD);
    PMIX_INFO_LOAD(&qual[0], PMIX_SESSION_INFO, &flag, PMIX_BOOL);
    PMIX_INFO_LOAD(&qual[1], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_SET_QUALIFIER(&qual[1]);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.copy = true;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.info = qual;
    cb.ninfo = 2;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        if (NULL != kv->value && PMIX_UINT32 == kv->value->type) {
            *out = kv->value->data.uint32;
            ok = true;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    PMIX_INFO_DESTRUCT(&qual[0]);
    PMIX_INFO_DESTRUCT(&qual[1]);
    return ok;
}

/* A segment that keeps outgrowing its estimate stops at a ceiling: the
 * max_segment_size parameter when it is set, and never past the
 * process's file-size limit. Growing a memfd past that limit raises
 * SIGXFSZ, which ends the process - so without the ceiling the second
 * case does not fail, it kills the test. Each refusal has to say what
 * stopped it, the job has to survive it, and the job's data has to build
 * once the ceiling is lifted. */
static void cap_case(pmix_gds_base_module_t *mod, FILE *log, const char *nsname,
                     const char *what, const char *needle_what)
{
    pmix_info_t reg[4];
    pmix_nspace_t ns;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    uint32_t nprocs = 1;
    char *nodemap = strdup(pmix_globals.hostname), *procmap = strdup("0");
    char name[160], needle[160];
    long mark;

    PMIX_INFO_LOAD(&reg[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&reg[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&reg[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    outgrow_load(&reg[3], "gds.test.cap.job");
    PMIX_LOAD_NSPACE(ns, nsname);
    rc = PMIx_server_register_nspace(ns, nprocs, reg, 4, NULL, NULL);
    for (int m = 0; m < 4; m++) {
        PMIX_INFO_DESTRUCT(&reg[m]);
    }
    free(nodemap);
    free(procmap);
    snprintf(name, sizeof(name), "%s: a job too large for it registers", what);
    report(name, registered(rc));
    if (!registered(rc)) {
        return;
    }
    mark = ftell(log);
    peer = mkgdspeer(nsname, nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    snprintf(name, sizeof(name), "%s: ...its job data is refused", what);
    report(name, PMIX_SUCCESS != rc);
    snprintf(needle, sizeof(needle), "segment for namespace=%s would need", nsname);
    snprintf(name, sizeof(name), "%s: ...saying so", what);
    report(name, 0 < count_in_log(log, mark, needle));
    snprintf(name, sizeof(name), "%s: ...and naming %s", what, needle_what);
    report(name, 0 < count_in_log(log, mark, needle_what));
    PMIX_RELEASE(peer);
}

static void test_shmem3_segment_ceiling(void)
{
    pmix_gds_base_module_t *mod;
    pmix_info_t dir;
    pmix_peer_t *peer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    const void *storage = NULL;
    size_t *cap;
    struct rlimit saved, small;
    pmix_nspace_t ns;
    FILE *log;
    int idx, saved_out, saved_err, failed_before = nfail;
    const size_t ceiling = 1024 * 1024;

    fprintf(stdout, "\n-- shmem3 segments stop growing at a ceiling --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }
    idx = pmix_mca_base_var_find("pmix", "gds", "shmem3", "max_segment_size");
    report("gds_shmem3_max_segment_size is registered", 0 <= idx);
    if (0 > idx || PMIX_SUCCESS != pmix_mca_base_var_get_value(idx, &storage, NULL, NULL) ||
        NULL == storage) {
        return;
    }
    cap = (size_t *) storage;
    report("...and defaults to no fixed ceiling", 0 == *cap);
    if (0 != getrlimit(RLIMIT_FSIZE, &saved)) {
        fprintf(stdout, "    SKIP  cannot read the file-size limit\n");
        return;
    }
    log = outgrow_capture_begin(&saved_out, &saved_err);
    if (NULL == log) {
        fprintf(stdout, "    SKIP  cannot capture the gds output\n");
        return;
    }

    *cap = ceiling;
    cap_case(mod, log, "gds-cap-param", "parameter", "gds_shmem3_max_segment_size");
    *cap = 0;

    /* the log is a file too: let it grow past the limit already reached */
    small = saved;
    small.rlim_cur = (off_t) ftell(log) + ceiling;
    if (RLIM_INFINITY != saved.rlim_max && small.rlim_cur > saved.rlim_max) {
        small.rlim_cur = saved.rlim_max;
    }
    if (0 == setrlimit(RLIMIT_FSIZE, &small)) {
        cap_case(mod, log, "gds-cap-fsize", "file-size limit", "RLIMIT_FSIZE");
        (void) setrlimit(RLIMIT_FSIZE, &saved);
    } else {
        fprintf(stdout, "    SKIP  cannot lower the file-size limit\n");
    }

    /* with the ceiling lifted, the job the parameter stopped builds */
    PMIX_LOAD_NSPACE(ns, "gds-cap-param");
    peer = mkgdspeer("gds-cap-param", 1, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("with no ceiling, the refused job builds", PMIX_SUCCESS == rc);
    report("...and its value reads back whole",
           PMIX_SUCCESS == rc && outgrow_reads_back(peer, "gds-cap-param", "gds.test.cap.job", NULL));
    PMIX_RELEASE(peer);

    outgrow_capture_end(log, saved_out, saved_err, failed_before);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIX_LOAD_NSPACE(ns, "gds-cap-fsize");
    PMIx_server_deregister_nspace(ns, NULL, NULL);
}

/* A session registered ahead of its first job, whose registration then
 * describes the session as well, holds what both said.
 *
 * The host's description waits for the first job, whose registration
 * builds the session's segment. The job's own PMIX_SESSION_INFO_ARRAY
 * used to go only into what was held, never into that segment, so a key
 * only the job named missed in every client and went to the server. Now
 * both reach the segment, and where both name a key the job's value is
 * the one held - as it is wherever a session is described again, and as
 * it is in gds/hash, which this case reads too. */
static void test_shmem3_session_job_adds(void)
{
    pmix_gds_base_module_t *mod, *hmod;
    pmix_info_t dir, reg[4], pre;
    pmix_data_array_t *sarr;
    pmix_info_t *sinfo;
    pmix_nspace_t ns;
    pmix_peer_t *peer, *hpeer;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    uint32_t nprocs = 1, sid = 34, one = 1, three = 3, two = 2, a = 0, b = 0, ha = 0, hb = 0;
    char *nodemap, *procmap;
    bool got_a, got_b, hgot_a, hgot_b;

    fprintf(stdout, "\n-- shmem3 session described by its host and by its first job --\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        return;
    }
    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "hash", PMIX_STRING);
    hmod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);

    PMIX_INFO_LOAD(&pre, "gds.test.both", &one, PMIX_UINT32);
    rc = PMIx_server_register_session(sid, &pre, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&pre);
    report("a session registers ahead of its first job", PMIX_SUCCESS == rc);

    nodemap = strdup(pmix_globals.hostname);
    procmap = strdup("0");
    PMIX_INFO_LOAD(&reg[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&reg[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&reg[2], PMIX_PROC_MAP, procmap, PMIX_STRING);
    PMIX_DATA_ARRAY_CREATE(sarr, 3, PMIX_INFO);
    sinfo = (pmix_info_t *) sarr->array;
    PMIX_INFO_LOAD(&sinfo[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_LOAD(&sinfo[1], "gds.test.both", &three, PMIX_UINT32);
    PMIX_INFO_LOAD(&sinfo[2], "gds.test.jobonly", &two, PMIX_UINT32);
    PMIX_INFO_CONSTRUCT(&reg[3]);
    PMIX_LOAD_KEY(reg[3].key, PMIX_SESSION_INFO_ARRAY);
    reg[3].value.type = PMIX_DATA_ARRAY;
    reg[3].value.data.darray = sarr;
    PMIX_LOAD_NSPACE(ns, "gds-sesjob");
    rc = PMIx_server_register_nspace(ns, nprocs, reg, 4, NULL, NULL);
    for (int n = 0; n < 4; n++) {
        PMIX_INFO_DESTRUCT(&reg[n]);
    }
    free(nodemap);
    free(procmap);
    report("...and its first job registers, describing the session too", registered(rc));
    if (!registered(rc)) {
        PMIx_server_deregister_session(sid, NULL, NULL);
        return;
    }

    peer = mkgdspeer("gds-sesjob", nprocs, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("...whose segments build", PMIX_SUCCESS == rc);

    got_b = session_uint32(peer, "gds-sesjob", sid, "gds.test.jobonly", &b);
    got_a = session_uint32(peer, "gds-sesjob", sid, "gds.test.both", &a);
    report("the key only the job named is in the session segment", got_b && two == b);
    report("the key both named holds the job's value", got_a && three == a);
    if (NULL != hmod) {
        hpeer = mkgdspeer("gds-sesjob", nprocs, hmod);
        hgot_b = session_uint32(hpeer, "gds-sesjob", sid, "gds.test.jobonly", &hb);
        hgot_a = session_uint32(hpeer, "gds-sesjob", sid, "gds.test.both", &ha);
        report("...as gds/hash says",
               hgot_a == got_a && hgot_b == got_b && ha == a && hb == b);
        if (!(hgot_a == got_a && hgot_b == got_b && ha == a && hb == b)) {
            fprintf(stdout, "        (shmem3: both=%s%u jobonly=%s%u; hash: both=%s%u jobonly=%s%u)\n",
                    got_a ? "" : "none ", (unsigned) a, got_b ? "" : "none ", (unsigned) b,
                    hgot_a ? "" : "none ", (unsigned) ha, hgot_b ? "" : "none ", (unsigned) hb);
        }
        PMIX_RELEASE(hpeer);
    }

    PMIX_RELEASE(peer);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIx_server_deregister_session(sid, NULL, NULL);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    /* line-buffer so a case that segfaults still shows which one it was -
     * several of these crash rather than fail against an unfixed library */
    setvbuf(stdout, NULL, _IOLBF, 0);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "=== gds datastore unit tests ===\n");

    test_assign_module();
    test_store_modex();
    test_store_modex_nspace_filter();
    test_store_modex_blob_info();
    test_store_modex_blob_flags();
    test_map_forms();
    test_map_empty_node();
    test_derived_proc_info();
    test_malformed_job_info();
    test_qualified_unmarked();
    test_qualified_many();
    test_mislabeled_info_arrays();
    test_scope_routing();
    test_one_copy();
    test_realm_classifiers();
    test_shmem3_job_segment();
    test_shmem3_restatement();
    test_shmem3_job_data_without_segments();
    test_shmem3_reply_refresh_keeps_job_segment();
    test_shmem3_shared_session();
    test_shmem3_session_owner();
    test_shmem3_modex_generations();
    test_shmem3_modex_outgrows_estimate();
    test_shmem3_job_outgrows_estimate();
    test_shmem3_registration_create_fails();
    test_shmem3_segment_ceiling();
    test_shmem3_session_job_adds();
    test_shmem3_modex_fold();
    test_shmem3_modex_skips_own();
    test_shmem3_local_scope();
    test_shmem3_one_copy();
    test_shmem3_tombstones();
    test_session_registration();
    test_session_registration_from_progress_thread();
    test_session_update();
    test_session_update_via_job();
    test_session_qualified_get();
    test_session_unnamed();
    test_register_resources_after_nspace();
    test_qualified_deregistration();

    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);

    PMIx_server_finalize();
    return (0 == nfail) ? 0 : 1;
}
