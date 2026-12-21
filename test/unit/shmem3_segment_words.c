/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/*
 * What gds/shmem3 publishes to its clients holds no address outside the
 * job's own segments.
 *
 * A client maps a segment at the address the server built it at and reads
 * it in place, so the pointers in it are pointers to other parts of the
 * job's segments. Nothing else in the server's address space means
 * anything to a client, so none of its addresses belong there: not the
 * allocator's, not a class's or a method table's, not a file name's, and
 * not one a PMIX_POINTER value carried in.
 *
 * This builds a segment of each kind - job, session, modex and local -
 * from values of many types, then reads each one word by word and looks
 * each word up in /proc/self/maps. A word that is an address in anything
 * mapped other than a segment fails. The address space held for the job's
 * later segments is mapped without access, and an address there is the
 * job's own.
 *
 * A segment is full of numbers too, and a number can equal an address.
 * Two kinds of match are therefore taken for numbers: a word that fits in
 * 32 bits, and one in a mapping larger than any program's memory - an
 * address sanitizer's shadow, which spans so much of the address space
 * that a pair of small integers lands in it.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCAN_NSPACE "gds-segscan"
/* part of the name every segment is made with */
#define SEGMENT_TAG "gds-shmem3"
#define MAX_MAPS    4096
/* larger than any mapping an address could be of: 1 TB */
#define SHADOW_SIZE ((uintptr_t) 1 << 40)

static int npass = 0;
static int nfail = 0;

static void report(const char *name, bool passed)
{
    fprintf(stdout, "  %s: %s\n", passed ? "PASS" : "FAIL", name);
    if (passed) {
        ++npass;
    } else {
        ++nfail;
    }
}

static pmix_server_module_t mymodule = {0};
static const uint8_t no_blob_flags = 0;

/* ------------------------------------------------------------------ */
/* the scan                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    uintptr_t start;
    uintptr_t end;
    bool segment;
    bool noaccess;
    char name[256];
} map_t;

static map_t maps[MAX_MAPS];
static size_t nmaps = 0;

static bool read_maps(void)
{
    char line[2 * PMIX_PATH_MAX], perms[8];
    unsigned long start, end;
    int at;
    FILE *fp;

    nmaps = 0;
    fp = fopen("/proc/self/maps", "r");
    if (NULL == fp) {
        return false;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        if (MAX_MAPS == nmaps) {
            fclose(fp);
            return false;
        }
        at = 0;
        if (3 != sscanf(line, "%lx-%lx %7s %*s %*s %*s %n", &start, &end, perms, &at)) {
            continue;
        }
        line[strcspn(line, "\n")] = '\0';
        maps[nmaps].start = start;
        maps[nmaps].end = end;
        maps[nmaps].noaccess = (0 == strncmp(perms, "---", 3));
        snprintf(maps[nmaps].name, sizeof(maps[nmaps].name), "%s", (0 < at) ? line + at : "");
        maps[nmaps].segment = (NULL != strstr(maps[nmaps].name, SEGMENT_TAG));
        ++nmaps;
    }
    fclose(fp);
    return true;
}

static const map_t *find_map(uintptr_t addr)
{
    for (size_t n = 0; n < nmaps; n++) {
        if (maps[n].start <= addr && addr < maps[n].end) {
            return &maps[n];
        }
    }
    return NULL;
}

/* Read every segment of a kind word by word. A segment with no pointer
 * into itself was not really read, so that fails too. */
static void scan_kind(const char *kind)
{
    char tag[64], what[128];
    size_t nseg = 0, own = 0, stray = 0;

    snprintf(tag, sizeof(tag), ".%s.", kind);
    for (size_t n = 0; n < nmaps; n++) {
        if (!maps[n].segment || NULL == strstr(maps[n].name, tag)) {
            continue;
        }
        ++nseg;
        const uintptr_t *w = (const uintptr_t *) maps[n].start;
        const size_t nw = (maps[n].end - maps[n].start) / sizeof(*w);
        for (size_t i = 0; i < nw; i++) {
            const map_t *m = (UINT32_MAX >= w[i]) ? NULL : find_map(w[i]);
            if (NULL == m || SHADOW_SIZE < m->end - m->start) {
                continue;
            }
            if (m->segment) {
                ++own;
            } else if (!m->noaccess) {
                if (10 > stray++) {
                    fprintf(stdout, "        %s+0x%zx holds 0x%" PRIxPTR ", in %s\n", kind,
                            i * sizeof(*w), w[i], ('\0' == m->name[0]) ? "(no name)" : m->name);
                }
            }
        }
    }
    fprintf(stdout, "    %s: %zu segment(s), %zu address(es) in the job's segments, %zu outside\n",
            kind, nseg, own, stray);
    snprintf(what, sizeof(what), "a %s segment was built and read", kind);
    report(what, 0 < nseg && 0 < own);
    snprintf(what, sizeof(what), "...and %s holds no address outside the job's segments", kind);
    report(what, 0 == stray);
}

/* ------------------------------------------------------------------ */
/* building one of each                                                 */
/* ------------------------------------------------------------------ */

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

/* A key/value pair of each shape a segment stores differently */
#define NKVS 10
static void load_kvs(pmix_kval_t *kvs)
{
    static int target;
    static const char *keys[NKVS] = {"scan.string", "scan.uint32", "scan.bytes",
                                     "scan.pointer", "scan.infos",  "scan.pointers",
                                     "scan.proc",    "scan.procs",  "scan.pinfo",
                                     "scan.pinfos"};
    pmix_byte_object_t bo = {.bytes = (char *) "0123456789", .size = 10};
    pmix_data_array_t *da;
    uint32_t u32 = 7;
    pmix_info_t *ip;
    pmix_proc_t dirty, *pp;
    pmix_proc_info_t *pi;
    const void *stale = &target;

    for (int n = 0; n < NKVS; n++) {
        PMIX_CONSTRUCT(&kvs[n], pmix_kval_t);
        kvs[n].key = strdup(keys[n]);
        PMIX_VALUE_CREATE(kvs[n].value, 1);
    }
    PMIX_VALUE_LOAD(kvs[0].value, "a string", PMIX_STRING);
    PMIX_VALUE_LOAD(kvs[1].value, &u32, PMIX_UINT32);
    PMIX_VALUE_LOAD(kvs[2].value, &bo, PMIX_BYTE_OBJECT);
    kvs[3].value->type = PMIX_POINTER;
    kvs[3].value->data.ptr = &target;

    da = PMIx_Data_array_create(2, PMIX_INFO);
    ip = (pmix_info_t *) da->array;
    PMIX_INFO_LOAD(&ip[0], "scan.nested.string", "nested", PMIX_STRING);
    PMIX_LOAD_KEY(ip[1].key, "scan.nested.pointer");
    ip[1].value.type = PMIX_POINTER;
    ip[1].value.data.ptr = &target;
    kvs[4].value->type = PMIX_DATA_ARRAY;
    kvs[4].value->data.darray = da;

    da = PMIx_Data_array_create(2, PMIX_POINTER);
    ((void **) da->array)[0] = &target;
    ((void **) da->array)[1] = &target;
    kvs[5].value->type = PMIX_DATA_ARRAY;
    kvs[5].value->data.darray = da;

    /* a process id whose namespace was written over older bytes: an
     * address is left after the terminator. Copied by assignment, since
     * loading one would clear them */
    memset(&dirty, 0, sizeof(dirty));
    snprintf(dirty.nspace, sizeof(dirty.nspace), "%s", SCAN_NSPACE);
    memcpy(&dirty.nspace[64], &stale, sizeof(stale));
    dirty.rank = 2;

    PMIX_PROC_CREATE(kvs[6].value->data.proc, 1);
    *kvs[6].value->data.proc = dirty;
    kvs[6].value->type = PMIX_PROC;

    da = PMIx_Data_array_create(2, PMIX_PROC);
    pp = (pmix_proc_t *) da->array;
    pp[0] = dirty;
    pp[1] = dirty;
    kvs[7].value->type = PMIX_DATA_ARRAY;
    kvs[7].value->data.darray = da;

    PMIX_PROC_INFO_CREATE(kvs[8].value->data.pinfo, 1);
    kvs[8].value->data.pinfo->proc = dirty;
    kvs[8].value->data.pinfo->hostname = strdup("scan-host");
    kvs[8].value->type = PMIX_PROC_INFO;

    da = PMIx_Data_array_create(2, PMIX_PROC_INFO);
    pi = (pmix_proc_info_t *) da->array;
    pi[0].proc = dirty;
    pi[1].proc = dirty;
    kvs[9].value->type = PMIX_DATA_ARRAY;
    kvs[9].value->data.darray = da;
}

static void load_info(pmix_info_t *info, const char *key, pmix_info_t *from, size_t nfrom)
{
    pmix_data_array_t *da = PMIx_Data_array_create(nfrom, PMIX_INFO);
    pmix_info_t *ip = (pmix_info_t *) da->array;

    for (size_t n = 0; n < nfrom; n++) {
        PMIX_INFO_XFER(&ip[n], &from[n]);
        PMIX_INFO_DESTRUCT(&from[n]);
    }
    PMIX_LOAD_KEY(info->key, key);
    info->value.type = PMIX_DATA_ARRAY;
    info->value.data.darray = da;
}

static pmix_status_t register_job(pmix_kval_t *kvs)
{
    pmix_info_t *info, sub[4];
    pmix_nspace_t ns;
    pmix_status_t rc;
    pmix_rank_t rank = 1;
    uint32_t nprocs = 4, sid = 77, univ = 8, zero = 0;
    uint16_t lrank = 1;
    char *nodemap = NULL;
    size_t n;

    if (0 > asprintf(&nodemap, "%s,segscan-node1", pmix_globals.hostname)) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_INFO_CREATE(info, 7 + NKVS);
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, "0-1;2-3", PMIX_STRING);

    PMIX_INFO_LOAD(&sub[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_LOAD(&sub[1], PMIX_UNIV_SIZE, &univ, PMIX_UINT32);
    for (n = 0; n < 2; n++) {
        /* a pointer and an array of infos holding one */
        PMIX_INFO_CONSTRUCT(&sub[2 + n]);
        PMIX_LOAD_KEY(sub[2 + n].key, kvs[3 + n].key);
        PMIx_Value_xfer(&sub[2 + n].value, kvs[3 + n].value);
    }
    load_info(&info[3], PMIX_SESSION_INFO_ARRAY, sub, 4);

    PMIX_INFO_LOAD(&sub[0], PMIX_RANK, &rank, PMIX_PROC_RANK);
    PMIX_INFO_LOAD(&sub[1], PMIX_LOCAL_RANK, &lrank, PMIX_UINT16);
    load_info(&info[4], PMIX_PROC_INFO_ARRAY, sub, 2);

    PMIX_INFO_LOAD(&sub[0], PMIX_APPNUM, &zero, PMIX_UINT32);
    PMIX_INFO_LOAD(&sub[1], PMIX_APP_SIZE, &nprocs, PMIX_UINT32);
    load_info(&info[5], PMIX_APP_INFO_ARRAY, sub, 2);

    PMIX_INFO_LOAD(&sub[0], PMIX_HOSTNAME, pmix_globals.hostname, PMIX_STRING);
    PMIX_INFO_LOAD(&sub[1], PMIX_NODEID, &zero, PMIX_UINT32);
    PMIX_INFO_LOAD(&sub[2], PMIX_HOSTNAME_ALIASES, "scan-alias0,scan-alias1", PMIX_STRING);
    load_info(&info[6], PMIX_NODE_INFO_ARRAY, sub, 3);

    for (n = 0; n < NKVS; n++) {
        PMIX_LOAD_KEY(info[7 + n].key, kvs[n].key);
        PMIx_Value_xfer(&info[7 + n].value, kvs[n].value);
    }
    PMIX_LOAD_NSPACE(ns, SCAN_NSPACE);
    rc = PMIx_server_register_nspace(ns, 2, info, 7 + NKVS, NULL, NULL);
    PMIX_INFO_FREE(info, 7 + NKVS);
    free(nodemap);
    return (PMIX_OPERATION_SUCCEEDED == rc) ? PMIX_SUCCESS : rc;
}

/* Commit a value for a local rank, as pmix_server_commit() does */
static pmix_status_t commit_one(pmix_peer_t *peer, pmix_scope_t scope, const pmix_kval_t *from)
{
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, SCAN_NSPACE, 1);
    kv = PMIX_NEW(pmix_kval_t);
    kv->key = strdup(from->key);
    PMIX_VALUE_CREATE(kv->value, 1);
    rc = PMIx_Value_xfer(kv->value, from->value);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_LOCAL_COMMITTING(rc, peer->nptr, peer, &proc, scope, kv);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, scope, kv);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_LOCAL_COMMITTED(rc, peer->nptr, peer, &proc, kv);
    }
    PMIX_RELEASE(kv);
    return rc;
}

/* What a reader gets for the job's PMIX_POINTER key: found, of that type,
 * and with no pointer */
static bool pointer_reads_null(pmix_peer_t *peer)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool ok = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, SCAN_NSPACE, PMIX_RANK_WILDCARD);
    cb.proc = &proc;
    cb.key = (char *) "scan.pointer";
    cb.scope = PMIX_INTERNAL;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        ok = (NULL != kv->value && PMIX_POINTER == kv->value->type &&
              NULL == kv->value->data.ptr);
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return ok;
}

int main(int argc, char **argv)
{
    pmix_gds_base_module_t *mod;
    pmix_kval_t kvs[NKVS];
    pmix_rank_t remote[2] = {2, 3};
    pmix_buffer_t *reply, *mbuf;
    pmix_peer_t *peer;
    pmix_status_t rc;
    pmix_info_t dir;
    pmix_server_trkr_t trk;
    int n;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    setvbuf(stdout, NULL, _IOLBF, 0);
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    fprintf(stdout, "=== what a shmem3 segment's words point to ===\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    mod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == mod || 0 != strcmp(mod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        PMIx_server_finalize();
        return 77;
    }

    load_kvs(kvs);
    rc = register_job(kvs);
    report("a job registers", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        goto done;
    }
    peer = mkgdspeer(SCAN_NSPACE, 4, mod);
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, peer, reply);
    PMIX_RELEASE(reply);
    report("its job and session segments build", PMIX_SUCCESS == rc);

    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    mbuf = PMIX_NEW(pmix_buffer_t);
    rc = build_modex_kvs(mbuf, SCAN_NSPACE, remote, 2, kvs, NKVS, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, SCAN_NSPACE, mbuf, &trk);
    }
    PMIX_RELEASE(mbuf);
    report("a modex generation builds", PMIX_SUCCESS == rc);

    rc = PMIX_SUCCESS;
    for (n = 0; n < NKVS && PMIX_SUCCESS == rc; n++) {
        rc = commit_one(peer, (0 == n % 2) ? PMIX_GLOBAL : PMIX_LOCAL, &kvs[n]);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    }
    report("a local generation builds", PMIX_SUCCESS == rc);

    report("/proc/self/maps can be read", read_maps());
    scan_kind("jobdata");
    scan_kind("session");
    scan_kind("modexdata");
    scan_kind("localdata");
    report("a PMIX_POINTER value reads back with no pointer", pointer_reads_null(peer));

    PMIX_GDS_DEL_NSPACE(rc, SCAN_NSPACE);
    PMIX_RELEASE(peer);

done:
    for (n = 0; n < NKVS; n++) {
        PMIX_DESTRUCT(&kvs[n]);
    }
    PMIx_server_finalize();
    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
