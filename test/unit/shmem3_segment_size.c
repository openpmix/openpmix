/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */
/*
 * How large the segments gds/shmem3 publishes are.
 *
 * A segment is made before it is known what it will hold, from a generous
 * estimate, and cut to what was allocated in it before it is published.
 * So:
 *
 *   - a published segment of any kind - job, session, modex, local, an
 *     addition to a job and an update to a session - is not left with
 *     the estimate's unused space, and everything in it reads back;
 *   - the largest a segment may be is compared with what the data needs,
 *     not with the estimate: data that fits is published though its
 *     estimate does not, and data that does not fit is refused;
 *   - a modex or local segment goes into one of the address slots held
 *     for them when its data fits one, though its estimate does not, and
 *     is built again, larger, when the data turns out not to.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"

#include "src/mca/base/pmix_mca_base_var.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/mca/gds/base/base.h"
#include "src/mca/gds/gds.h"
#include "src/server/pmix_server_ops.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define KB ((size_t) 1024)
#define MB (1024 * KB)
/* bytes in a value whose size does not matter */
#define SMALL ((size_t) 64)
/* the address slot test_slot() sets */
#define SLOT  (4 * MB)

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

static void report2(const char *what, const char *name, bool passed)
{
    char line[256];

    snprintf(line, sizeof(line), "%s: %s", what, name);
    report(line, passed);
}

static pmix_server_module_t mymodule = {0};
static const uint8_t no_blob_flags = 0;
static pmix_gds_base_module_t *shmod;

/* ------------------------------------------------------------------ */
/* what is published                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    size_t nseg;      /* segments of the kind */
    size_t largest;   /* size of the largest */
    size_t nbig;      /* segments larger than SLOT */
    size_t unwritten; /* most space any has that was never written */
} sizes_t;

/* Measure the segments of a kind, through the descriptors held on them.
 * A page of a segment that was never written has no memory behind it. */
static sizes_t measure(const char *tag)
{
    sizes_t s = {0};
    char target[PMIX_PATH_MAX];
    struct dirent *de;
    struct stat st;
    ssize_t got;
    DIR *d;

    d = opendir("/proc/self/fd");
    if (NULL == d) {
        return s;
    }
    while (NULL != (de = readdir(d))) {
        got = readlinkat(dirfd(d), de->d_name, target, sizeof(target) - 1);
        if (0 >= got) {
            continue;
        }
        target[got] = '\0';
        if (NULL == strstr(target, "gds-shmem3") || NULL == strstr(target, tag) ||
            0 != fstat(atoi(de->d_name), &st)) {
            continue;
        }
        const size_t size = (size_t) st.st_size;
        const size_t held = (size_t) st.st_blocks * 512;
        ++s.nseg;
        if (SLOT < size) {
            ++s.nbig;
        }
        if (size > s.largest) {
            s.largest = size;
        }
        if (size > held && size - held > s.unwritten) {
            s.unwritten = size - held;
        }
    }
    closedir(d);
    return s;
}

/* Whether a mapping of a kind is followed directly by address
 * space held without access - what is left of the slot it is in */
static bool in_a_slot(const char *tag)
{
    char line[2 * PMIX_PATH_MAX], perms[8];
    unsigned long start, end, segend = 0;
    bool ok = false;
    FILE *fp = fopen("/proc/self/maps", "r");

    if (NULL == fp) {
        return false;
    }
    while (NULL != fgets(line, sizeof(line), fp)) {
        if (3 != sscanf(line, "%lx-%lx %7s", &start, &end, perms)) {
            continue;
        }
        if (0 != segend && start == segend && 0 == strncmp(perms, "---", 3)) {
            ok = true;
        }
        if (NULL != strstr(line, "gds-shmem3") && NULL != strstr(line, tag)) {
            segend = end;
        } else {
            segend = 0;
        }
    }
    fclose(fp);
    return ok;
}

/* ------------------------------------------------------------------ */
/* building them                                                        */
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

/* A modex payload of one value from each rank, kvs[n] from ranks[n] */
static pmix_status_t build_modex_kvs(pmix_buffer_t *out, const char *nspace,
                                     pmix_rank_t *ranks, size_t nranks,
                                     pmix_kval_t *kvs, uint8_t collect)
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
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &no_blob_flags, 1, PMIX_UINT8);
        }
        if (PMIX_SUCCESS == rc) {
            PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, &pbkt, &kvs[n], 1, PMIX_KVAL);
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

/* A string of len characters, different for each seed */
static char *text(size_t len, unsigned seed)
{
    char *s = malloc(len + 1);

    if (NULL == s) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    for (size_t n = 0; n < len; n++) {
        seed = seed * 1103515245u + 12345u;
        s[n] = (char) ('a' + (seed >> 16) % 26);
    }
    s[len] = '\0';
    return s;
}

/* Register a job, with a session of its own, each holding len bytes */
static bool start_job(const char *nspace, uint32_t sid, size_t len, pmix_peer_t **peer)
{
    pmix_info_t info[5], *ip;
    pmix_data_array_t *da;
    pmix_nspace_t ns;
    pmix_buffer_t *reply;
    pmix_status_t rc;
    uint32_t nprocs = 4;
    char *nodemap = NULL, *big = text(len, 1), *sbig = text(len, 2);

    if (0 > asprintf(&nodemap, "%s,segsize-node1", pmix_globals.hostname)) {
        exit(1);
    }
    PMIX_INFO_LOAD(&info[0], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[1], PMIX_NODE_MAP, nodemap, PMIX_STRING);
    PMIX_INFO_LOAD(&info[2], PMIX_PROC_MAP, "0-1;2-3", PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], "size.job", big, PMIX_STRING);
    da = PMIx_Data_array_create(2, PMIX_INFO);
    ip = (pmix_info_t *) da->array;
    PMIX_INFO_LOAD(&ip[0], PMIX_SESSION_ID, &sid, PMIX_UINT32);
    PMIX_INFO_LOAD(&ip[1], "size.session", sbig, PMIX_STRING);
    PMIX_INFO_CONSTRUCT(&info[4]);
    PMIX_LOAD_KEY(info[4].key, PMIX_SESSION_INFO_ARRAY);
    info[4].value.type = PMIX_DATA_ARRAY;
    info[4].value.data.darray = da;

    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, 2, info, 5, NULL, NULL);
    for (int n = 0; n < 5; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    free(nodemap);
    free(big);
    free(sbig);
    *peer = mkgdspeer(nspace, nprocs, shmod);
    if (PMIX_SUCCESS != rc && PMIX_OPERATION_SUCCEEDED != rc) {
        return false;
    }
    reply = PMIX_NEW(pmix_buffer_t);
    PMIX_GDS_REGISTER_JOB_INFO(rc, *peer, reply);
    PMIX_RELEASE(reply);
    return PMIX_SUCCESS == rc;
}

static void end_job(const char *nspace, uint32_t sid, pmix_peer_t *peer)
{
    pmix_nspace_t ns;

    PMIX_RELEASE(peer);
    PMIX_LOAD_NSPACE(ns, nspace);
    PMIx_server_deregister_nspace(ns, NULL, NULL);
    PMIx_server_deregister_session(sid, NULL, NULL);
}

/* Load a string of len characters, or if ninfos is given an array of that
 * many small infos: those take many times the room stored that they do
 * packed, so they need more than their size suggests */
static void load_value(pmix_value_t *value, size_t len, size_t ninfos, unsigned seed)
{
    pmix_data_array_t *da;
    pmix_info_t *ip;
    char *val, k[16];

    if (0 == ninfos) {
        val = text(len, seed);
        PMIX_VALUE_LOAD(value, val, PMIX_STRING);
        free(val);
        return;
    }
    da = PMIx_Data_array_create(ninfos, PMIX_INFO);
    ip = (pmix_info_t *) da->array;
    for (uint32_t n = 0; n < ninfos; n++) {
        snprintf(k, sizeof(k), "k%u", (unsigned) n);
        PMIX_INFO_LOAD(&ip[n], k, &n, PMIX_UINT32);
    }
    value->type = PMIX_DATA_ARRAY;
    value->data.darray = da;
}

/* One generation: a small value from rank 2 and one of len bytes, or of
 * ninfos infos, from rank 3. The first rank's is the small one because the
 * segment's key index is sized from it, for as many keys as that many
 * bytes could be. */
static pmix_status_t store_modex(pmix_peer_t *peer, const char *nspace, const char *key,
                                 size_t len, size_t ninfos)
{
    pmix_rank_t remote[2] = {2, 3};
    pmix_server_trkr_t trk;
    pmix_buffer_t *buf;
    pmix_status_t rc;
    pmix_kval_t kvs[2];

    for (int n = 0; n < 2; n++) {
        PMIX_CONSTRUCT(&kvs[n], pmix_kval_t);
        kvs[n].key = strdup(key);
        PMIX_VALUE_CREATE(kvs[n].value, 1);
    }
    load_value(kvs[0].value, SMALL, 0, 3);
    load_value(kvs[1].value, len, ninfos, 3);
    memset(&trk, 0, sizeof(trk));
    trk.collect_type = PMIX_COLLECT_YES;
    buf = PMIX_NEW(pmix_buffer_t);
    rc = build_modex_kvs(buf, nspace, remote, 2, kvs, PMIX_COLLECT_YES);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_MODEX(rc, peer, nspace, buf, &trk);
    }
    PMIX_RELEASE(buf);
    PMIX_DESTRUCT(&kvs[0]);
    PMIX_DESTRUCT(&kvs[1]);
    return rc;
}

/* One generation of what rank 1, a local one, committed */
static pmix_status_t store_local(pmix_peer_t *peer, const char *nspace, const char *key,
                                 size_t len, size_t ninfos)
{
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;

    PMIX_LOAD_PROCID(&proc, nspace, 1);
    kv = PMIX_NEW(pmix_kval_t);
    kv->key = strdup(key);
    PMIX_VALUE_CREATE(kv->value, 1);
    load_value(kv->value, len, ninfos, 4);
    PMIX_GDS_LOCAL_COMMITTING(rc, peer->nptr, peer, &proc, PMIX_GLOBAL, kv);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_STORE_KV(rc, pmix_globals.mypeer, &proc, PMIX_GLOBAL, kv);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_LOCAL_COMMITTED(rc, peer->nptr, peer, &proc, kv);
    }
    PMIX_RELEASE(kv);
    if (PMIX_SUCCESS == rc) {
        PMIX_GDS_BUILD_LOCAL(rc, peer->nptr);
    }
    return rc;
}

/* Whether a value reads back whole: len bytes, made from seed */
static bool reads(pmix_peer_t *peer, const char *nspace, pmix_rank_t rank, const char *key,
                  size_t len, unsigned seed, const uint32_t *sid)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_info_t qual[2];
    pmix_kval_t *kv;
    pmix_status_t rc;
    bool flag = true, ok = false;
    char *want = text(len, seed);

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.copy = true;
    if (NULL != sid) {
        PMIX_INFO_LOAD(&qual[0], PMIX_SESSION_INFO, &flag, PMIX_BOOL);
        PMIX_INFO_LOAD(&qual[1], PMIX_SESSION_ID, sid, PMIX_UINT32);
        cb.info = qual;
        cb.ninfo = 2;
    }
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        ok = (NULL != kv->value && PMIX_STRING == kv->value->type &&
              NULL != kv->value->data.string && 0 == strcmp(want, kv->value->data.string));
    }
    if (!ok) {
        fprintf(stdout, "        (fetch of %s: %s)\n", key, PMIx_Error_string(rc));
    }
    cb.key = NULL;
    cb.proc = NULL;
    cb.info = NULL;
    cb.ninfo = 0;
    PMIX_DESTRUCT(&cb);
    free(want);
    return ok;
}

/* Whether an array of ninfos infos reads back, each as it was loaded */
static bool reads_infos(pmix_peer_t *peer, const char *nspace, pmix_rank_t rank,
                        const char *key, size_t ninfos)
{
    pmix_cb_t cb;
    pmix_proc_t proc;
    pmix_kval_t *kv;
    pmix_status_t rc;
    pmix_info_t *ip;
    char k[16];
    bool ok = false;

    PMIX_CONSTRUCT(&cb, pmix_cb_t);
    PMIX_LOAD_PROCID(&proc, nspace, rank);
    cb.proc = &proc;
    cb.key = (char *) key;
    cb.scope = PMIX_SCOPE_UNDEF;
    cb.copy = true;
    PMIX_GDS_FETCH_KV(rc, peer, &cb);
    if (PMIX_SUCCESS == rc && 1 == pmix_list_get_size(&cb.kvs)) {
        kv = (pmix_kval_t *) pmix_list_get_first(&cb.kvs);
        ok = (NULL != kv->value && PMIX_DATA_ARRAY == kv->value->type &&
              NULL != kv->value->data.darray && ninfos == kv->value->data.darray->size);
        ip = ok ? (pmix_info_t *) kv->value->data.darray->array : NULL;
        for (uint32_t n = 0; ok && n < ninfos; n++) {
            snprintf(k, sizeof(k), "k%u", (unsigned) n);
            ok = PMIX_CHECK_KEY(&ip[n], k) && n == ip[n].value.data.uint32;
        }
    }
    cb.key = NULL;
    cb.proc = NULL;
    PMIX_DESTRUCT(&cb);
    return ok;
}

/* ------------------------------------------------------------------ */
/* the cases                                                            */
/* ------------------------------------------------------------------ */

/* Check the segments of a kind, of which there must now be nseg. A few
 * pages of slack: a table that has little in it can span a page or two
 * that nothing was written to. */
static void check_kind(const char *what, const char *tag, size_t nseg, size_t atleast)
{
    const sizes_t s = measure(tag);

    fprintf(stdout, "    %s: %zu segment(s), largest %zu B, at most %zu B never written\n", what,
            s.nseg, s.largest, s.unwritten);
    report2(what, "published, and holds the data", nseg == s.nseg && atleast <= s.largest);
    report2(what, "...and has no space left over",
            0 < s.nseg && s.unwritten <= 4 * (size_t) sysconf(_SC_PAGESIZE));
}

static void test_cut_to_size(void)
{
    const char *ns = "size-cut";
    uint32_t sid = 91;
    const size_t len = 256 * KB;
    pmix_peer_t *peer;
    pmix_nspace_t nspace;
    pmix_info_t info;
    pmix_status_t rc;
    char *val;

    fprintf(stdout, "\n-- a segment is as large as what it holds --\n");
    report("a job and its session build", start_job(ns, sid, len, &peer));
    check_kind("job", "size-cut.jobdata", 1, len);
    check_kind("session", ".session", 1, len);
    report("...the job's value reads", reads(peer, ns, PMIX_RANK_WILDCARD, "size.job", len, 1, NULL));
    report("...the session's value reads",
           reads(peer, ns, PMIX_RANK_WILDCARD, "size.session", len, 2, &sid));

    report("a modex generation builds", PMIX_SUCCESS == store_modex(peer, ns, "size.modex", len, 0));
    check_kind("modex", "size-cut.modexdata", 1, len);
    report("...both ranks' values read",
           reads(peer, ns, 2, "size.modex", SMALL, 3, NULL) &&
           reads(peer, ns, 3, "size.modex", len, 3, NULL));

    report("a local generation builds", PMIX_SUCCESS == store_local(peer, ns, "size.local", len, 0));
    check_kind("local", "size-cut.localdata", 1, len);
    report("...its value reads", reads(peer, ns, 1, "size.local", len, 4, NULL));

    /* more of the same kind, so each is measured with the one before */
    PMIX_LOAD_NSPACE(nspace, ns);
    val = text(len, 5);
    PMIX_INFO_LOAD(&info, "size.added", val, PMIX_STRING);
    rc = PMIx_server_register_nspace(nspace, -1, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    report("an addition to the job builds",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    check_kind("job addition", "size-cut.jobdata.", 2, len);
    report("...its value reads", reads(peer, ns, PMIX_RANK_WILDCARD, "size.added", len, 5, NULL));

    PMIX_INFO_LOAD(&info, "size.sesupd", val, PMIX_STRING);
    rc = PMIx_server_register_session(sid, &info, 1, NULL, NULL);
    PMIX_INFO_DESTRUCT(&info);
    free(val);
    report("an update to the session builds",
           PMIX_SUCCESS == rc || PMIX_OPERATION_SUCCEEDED == rc);
    check_kind("session update", ".session", 2, len);
    report("...its value reads",
           reads(peer, ns, PMIX_RANK_WILDCARD, "size.sesupd", len, 5, &sid));
    end_job(ns, sid, peer);
}

static void test_limit(size_t *cap)
{
    const char *ns = "size-limit";
    uint32_t sid = 92;
    const size_t len = 900 * KB;
    pmix_peer_t *peer;

    fprintf(stdout, "\n-- the limit is on the data, not on the estimate --\n");
    *cap = 2 * MB;
    report("a job that fits the limit builds", start_job(ns, sid, len, &peer));
    report("...the job's value reads", reads(peer, ns, PMIX_RANK_WILDCARD, "size.job", len, 1, NULL));
    report("...the session's value reads",
           reads(peer, ns, PMIX_RANK_WILDCARD, "size.session", len, 2, &sid));
    report("a modex that fits builds", PMIX_SUCCESS == store_modex(peer, ns, "size.modex", len, 0));
    report("...and reads", reads(peer, ns, 2, "size.modex", SMALL, 3, NULL) &&
                           reads(peer, ns, 3, "size.modex", len, 3, NULL));
    report("a local generation that fits builds",
           PMIX_SUCCESS == store_local(peer, ns, "size.local", len, 0));
    report("...and reads", reads(peer, ns, 1, "size.local", len, 4, NULL));

    fprintf(stdout, "    (refusals follow)\n");
    report("a modex that does not fit is refused",
           PMIX_SUCCESS != store_modex(peer, ns, "size.modex2", 4 * MB, 0));
    report("a local generation that does not fit is refused",
           PMIX_SUCCESS != store_local(peer, ns, "size.local2", 4 * MB, 0));
    report("...and what was published before still reads",
           reads(peer, ns, 2, "size.modex", SMALL, 3, NULL) &&
           reads(peer, ns, 1, "size.local", len, 4, NULL));
    *cap = 0;
    end_job(ns, sid, peer);
}

static void test_slot(size_t *slot)
{
    const char *ns = "size-slot";
    uint32_t sid = 93;
    const size_t len = MB, ninfos = 20000, saved = *slot;
    pmix_peer_t *peer;

    fprintf(stdout, "\n-- data that fits an address slot goes in one --\n");
    *slot = SLOT;
    report("a job builds", start_job(ns, sid, KB, &peer));
    report("a modex whose estimate is past the slot builds",
           PMIX_SUCCESS == store_modex(peer, ns, "size.modex", len, 0));
    report("...in a slot", in_a_slot("size-slot.modexdata"));
    report("...and reads", reads(peer, ns, 2, "size.modex", SMALL, 3, NULL) &&
                           reads(peer, ns, 3, "size.modex", len, 3, NULL));
    report("a local generation whose estimate is past the slot builds",
           PMIX_SUCCESS == store_local(peer, ns, "size.local", len, 0));
    report("...in a slot", in_a_slot("size-slot.localdata"));
    report("...and reads", reads(peer, ns, 1, "size.local", len, 4, NULL));

    report("a modex larger than a slot builds",
           PMIX_SUCCESS == store_modex(peer, ns, "size.modex2", 5 * MB, 0));
    report("...outside the slots", 1 == measure("size-slot.modexdata").nbig);
    report("...and reads", reads(peer, ns, 2, "size.modex2", SMALL, 3, NULL) &&
                           reads(peer, ns, 3, "size.modex2", 5 * MB, 3, NULL));

    /* small enough packed to look as if it fits a slot, and not so stored */
    report("a modex that turns out not to fit a slot builds",
           PMIX_SUCCESS == store_modex(peer, ns, "size.modex3", 0, ninfos));
    report("...outside the slots", 2 == measure("size-slot.modexdata").nbig);
    report("...and reads", reads(peer, ns, 2, "size.modex3", SMALL, 3, NULL) &&
                           reads_infos(peer, ns, 3, "size.modex3", ninfos));
    report("a local generation that turns out not to builds",
           PMIX_SUCCESS == store_local(peer, ns, "size.local3", 0, ninfos));
    report("...outside the slots", 1 == measure("size-slot.localdata").nbig);
    report("...and reads", reads_infos(peer, ns, 1, "size.local3", ninfos));
    *slot = saved;
    end_job(ns, sid, peer);
}

static size_t *param(const char *name)
{
    const void *storage = NULL;
    int idx = pmix_mca_base_var_find("pmix", "gds", "shmem3", name);

    if (0 > idx || PMIX_SUCCESS != pmix_mca_base_var_get_value(idx, &storage, NULL, NULL)) {
        return NULL;
    }
    return (size_t *) storage;
}

int main(int argc, char **argv)
{
    size_t *cap, *slot;
    pmix_status_t rc;
    pmix_info_t dir;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    setvbuf(stdout, NULL, _IOLBF, 0);
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    fprintf(stdout, "=== how large a shmem3 segment is ===\n");

    PMIX_INFO_LOAD(&dir, PMIX_GDS_MODULE, "shmem3", PMIX_STRING);
    shmod = pmix_gds_base_assign_module(&dir, 1);
    PMIX_INFO_DESTRUCT(&dir);
    if (NULL == shmod || 0 != strcmp(shmod->name, "shmem3")) {
        fprintf(stdout, "    SKIP  shmem3 is not available in this build\n");
        PMIx_server_finalize();
        return 77;
    }
    cap = param("max_segment_size");
    slot = param("arena_slot_size");
    report("the size parameters are registered", NULL != cap && NULL != slot);
    if (NULL != cap && NULL != slot) {
        test_cut_to_size();
        test_limit(cap);
        test_slot(slot);
    }

    PMIx_server_finalize();
    fprintf(stdout, "\n=== %d passed, %d failed ===\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
