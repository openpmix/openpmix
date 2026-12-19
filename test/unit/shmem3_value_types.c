/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Every value type reaches a gds/shmem3 client through its segments.
 *
 * The server copies what a host registers, and what clients commit, into
 * segments that every client of the job maps at the address the server
 * wrote them. A client then copies a value out of the segment into its
 * own memory. That only works if the stored copy reaches nothing outside
 * the segment, at any depth, and this test reads back the values that
 * have not:
 *
 *   - an array of values whose elements hold strings, bytes and an array
 *     of strings: their contents were copied to the server's heap, and a
 *     client reading one followed a pointer into the server;
 *   - an array of info whose element is flagged PMIX_INFO_PERSISTENT -
 *     its value "not the copy's to release": the flag travels with the
 *     info, and the server's copy into the segment shared the value it
 *     had unpacked instead of copying it;
 *   - a cpuset, a topology and a data buffer, at the top level and inside
 *     an array of info: hwloc and the data-buffer copy allocate from the
 *     heap, so these were kept out of the segments altogether and every
 *     read of one was a round trip to the server.
 *
 * Both are checked twice: as job-level data the host registers (the job
 * segment), and as data one rank commits at PMIX_LOCAL and a peer on the
 * node reads after a fence (the local generation).
 *
 * The reads carry PMIX_OPTIONAL, which keeps them in the client's own
 * store: a value the segment does not hold is then not found, rather than
 * fetched from the server. Where the client is not on shmem3 (any build
 * other than 64-bit Linux), the values are read without it, which checks
 * them and nothing else.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/client/pmix_client_ops.h"
#include "src/include/pmix_globals.h"
#include "src/mca/gds/gds.h"
#include "src/mca/gds/base/base.h"

#include <hwloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define NSPACE "valtypes"
#define NPROCS 2

#define KEY_NESTED  "sut.nested"
#define KEY_CPUSET  "sut.cpuset"
#define KEY_TOPO    "sut.topo"
#define KEY_DBUF    "sut.dbuf"
#define KEY_INFOARR "sut.infoarr"
#define KEY_INNER   "sut.inner"
#define KEY_PERSIST "sut.persist"

#define PERSIST_STR "not the copy's to release"

#define CPUS        "0-3,8"
#define DBUF_INT    42
#define DBUF_STR    "a packed string"

/* exit codes the client reports with */
#define CLIENT_OK         0
#define CLIENT_ERROR      1
#define CLIENT_CHECK_FAIL 2

static int npass = 0, nfail = 0;

static void report(const char *what, bool ok)
{
    fprintf(stdout, "  %s: %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) {
        npass++;
    } else {
        nfail++;
    }
}

/* ------------------------------------------------------------------ */
/* the values                                                          */
/* ------------------------------------------------------------------ */

/* an array of values holding a string (the tag), bytes and an array of
 * strings */
static void load_nested(pmix_value_t *v, const char *tag)
{
    pmix_data_array_t *d = PMIx_Data_array_create(3, PMIX_VALUE);
    pmix_value_t *e = (pmix_value_t *) d->array;
    pmix_byte_object_t bo = {.bytes = (char *) "0123456789", .size = 10};
    pmix_data_array_t *strs = PMIx_Data_array_create(2, PMIX_STRING);

    PMIx_Value_load(&e[0], tag, PMIX_STRING);
    PMIx_Value_load(&e[1], &bo, PMIX_BYTE_OBJECT);
    ((char **) strs->array)[0] = strdup("one");
    ((char **) strs->array)[1] = strdup("two");
    e[2].type = PMIX_DATA_ARRAY;
    e[2].data.darray = strs;
    PMIx_Value_construct(v);
    v->type = PMIX_DATA_ARRAY;
    v->data.darray = d;
}

static bool check_nested(const pmix_value_t *v, const char *tag)
{
    const pmix_data_array_t *d, *strs;
    const pmix_value_t *e;

    if (PMIX_DATA_ARRAY != v->type || NULL == (d = v->data.darray) ||
        PMIX_VALUE != d->type || 3 != d->size) {
        return false;
    }
    e = (const pmix_value_t *) d->array;
    if (PMIX_STRING != e[0].type || 0 != strcmp(tag, e[0].data.string)) {
        return false;
    }
    if (PMIX_BYTE_OBJECT != e[1].type || 10 != e[1].data.bo.size ||
        0 != memcmp("0123456789", e[1].data.bo.bytes, 10)) {
        return false;
    }
    if (PMIX_DATA_ARRAY != e[2].type || NULL == (strs = e[2].data.darray) ||
        PMIX_STRING != strs->type || 2 != strs->size ||
        0 != strcmp("one", ((char **) strs->array)[0]) ||
        0 != strcmp("two", ((char **) strs->array)[1])) {
        return false;
    }
    return true;
}

static void load_cpuset(pmix_value_t *v, const char *list)
{
    pmix_cpuset_t cs;

    PMIX_CPUSET_CONSTRUCT(&cs);
    cs.source = strdup("hwloc");
    cs.bitmap = hwloc_bitmap_alloc();
    hwloc_bitmap_list_sscanf(cs.bitmap, list);
    PMIx_Value_construct(v);
    PMIx_Value_load(v, &cs, PMIX_PROC_CPUSET);
    PMIX_CPUSET_DESTRUCT(&cs);
}

static bool check_cpuset(const pmix_value_t *v, const char *list)
{
    char *got = NULL;
    bool ok;

    if (PMIX_PROC_CPUSET != v->type || NULL == v->data.cpuset ||
        NULL == v->data.cpuset->source ||
        0 != strncmp("hwloc", v->data.cpuset->source, 5) ||
        NULL == v->data.cpuset->bitmap) {
        return false;
    }
    if (0 > hwloc_bitmap_list_asprintf(&got, v->data.cpuset->bitmap)) {
        return false;
    }
    ok = (0 == strcmp(list, got));
    free(got);
    return ok;
}

static void load_dbuf(pmix_value_t *v)
{
    pmix_data_buffer_t buf;
    int32_t i = DBUF_INT;
    char *s = DBUF_STR;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    PMIx_Data_pack(NULL, &buf, &i, 1, PMIX_INT32);
    PMIx_Data_pack(NULL, &buf, &s, 1, PMIX_STRING);
    PMIx_Value_construct(v);
    PMIx_Value_load(v, &buf, PMIX_DATA_BUFFER);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
}

static bool check_dbuf(const pmix_value_t *v)
{
    int32_t i = 0, cnt = 1;
    char *s = NULL;
    bool ok;

    if (PMIX_DATA_BUFFER != v->type || NULL == v->data.dbuf) {
        return false;
    }
    if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, v->data.dbuf, &i, &cnt, PMIX_INT32)) {
        return false;
    }
    cnt = 1;
    if (PMIX_SUCCESS != PMIx_Data_unpack(NULL, v->data.dbuf, &s, &cnt, PMIX_STRING)) {
        return false;
    }
    ok = (DBUF_INT == i && NULL != s && 0 == strcmp(DBUF_STR, s));
    free(s);
    return ok;
}

/* the same node's topology: as many PUs as our own */
static bool check_topo(const pmix_value_t *v)
{
    pmix_topology_t mine = PMIX_TOPOLOGY_STATIC_INIT;
    bool ok;

    if (PMIX_TOPO != v->type || NULL == v->data.topo || NULL == v->data.topo->source ||
        0 != strncmp("hwloc", v->data.topo->source, 5) || NULL == v->data.topo->topology) {
        return false;
    }
    if (PMIX_SUCCESS != PMIx_Load_topology(&mine) || NULL == mine.topology) {
        return false;
    }
    ok = (0 < hwloc_get_nbobjs_by_type(v->data.topo->topology, HWLOC_OBJ_PU) &&
          hwloc_get_nbobjs_by_type(mine.topology, HWLOC_OBJ_PU) ==
              hwloc_get_nbobjs_by_type(v->data.topo->topology, HWLOC_OBJ_PU));
    PMIx_Topology_destruct(&mine);
    return ok;
}

/* an array of info holding a cpuset */
static void load_infoarr(pmix_value_t *v)
{
    pmix_data_array_t *d = PMIx_Data_array_create(1, PMIX_INFO);
    pmix_info_t *i = (pmix_info_t *) d->array;
    pmix_value_t cs;

    load_cpuset(&cs, CPUS);
    PMIX_LOAD_KEY(i[0].key, KEY_INNER);
    PMIx_Value_xfer(&i[0].value, &cs);
    PMIx_Value_destruct(&cs);
    PMIx_Value_construct(v);
    v->type = PMIX_DATA_ARRAY;
    v->data.darray = d;
}

static bool check_infoarr(const pmix_value_t *v)
{
    const pmix_data_array_t *d = v->data.darray;
    const pmix_info_t *i;

    if (PMIX_DATA_ARRAY != v->type || NULL == d || PMIX_INFO != d->type || 1 != d->size) {
        return false;
    }
    i = (const pmix_info_t *) d->array;
    return PMIx_Check_key(i[0].key, KEY_INNER) && check_cpuset(&i[0].value, CPUS);
}

/* an array of info whose one element says its value is not its own */
static void load_persist(pmix_value_t *v)
{
    static char str[] = PERSIST_STR;
    pmix_data_array_t *d = PMIx_Data_array_create(1, PMIX_INFO);
    pmix_info_t *i = (pmix_info_t *) d->array;

    PMIX_LOAD_KEY(i[0].key, KEY_INNER);
    i[0].value.type = PMIX_STRING;
    i[0].value.data.string = str;
    i[0].flags |= PMIX_INFO_PERSISTENT;
    PMIx_Value_construct(v);
    v->type = PMIX_DATA_ARRAY;
    v->data.darray = d;
}

static bool check_persist(const pmix_value_t *v)
{
    const pmix_data_array_t *d = v->data.darray;
    const pmix_info_t *i;

    if (PMIX_DATA_ARRAY != v->type || NULL == d || PMIX_INFO != d->type || 1 != d->size) {
        return false;
    }
    i = (const pmix_info_t *) d->array;
    return PMIx_Check_key(i[0].key, KEY_INNER) && PMIX_STRING == i[0].value.type &&
           NULL != i[0].value.data.string && 0 == strcmp(PERSIST_STR, i[0].value.data.string);
}

/* ------------------------------------------------------------------ */
/* the client                                                          */
/* ------------------------------------------------------------------ */

static bool on_shmem3 = false;

static pmix_value_t *get(const pmix_proc_t *proc, const char *key)
{
    pmix_value_t *val = NULL;
    pmix_info_t opt;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&opt, PMIX_OPTIONAL, NULL, PMIX_BOOL);
    rc = PMIx_Get(proc, key, on_shmem3 ? &opt : NULL, on_shmem3 ? 1 : 0, &val);
    PMIX_INFO_DESTRUCT(&opt);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "  client: get of %s from rank %d: %s\n", key, (int) proc->rank,
                PMIx_Error_string(rc));
        return NULL;
    }
    return val;
}

static int check_one(const char *what, pmix_value_t *val, bool ok)
{
    int bad = (NULL != val && ok) ? 0 : 1;

    fprintf(stdout, "  client: %s: %s\n", what,
            (NULL == val) ? "not found" : (ok ? "as stored" : "WRONG"));
    if (NULL != val) {
        PMIX_VALUE_RELEASE(val);
    }
    return bad;
}

static int run_client(void)
{
    pmix_proc_t myproc, proc;
    pmix_peer_t *srv;
    pmix_value_t val, *v;
    pmix_info_t info;
    pmix_status_t rc;
    bool flag = true;
    char tag[32], peertag[32], cpus[32], peercpus[32];
    int bad = 0;
    pmix_rank_t peer;

    rc = PMIx_Init(&myproc, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  client: PMIx_Init failed: %s\n", PMIx_Error_string(rc));
        return CLIENT_ERROR;
    }
    srv = pmix_client_globals.myserver;
    on_shmem3 = (NULL != srv && NULL != srv->nptr && NULL != PMIX_GDS_PEER_MODULE(srv) &&
                 0 == strcmp(PMIX_GDS_PEER_MODULE(srv)->name, "shmem3"));
    if (0 == myproc.rank) {
        fprintf(stdout, "  client: on %s\n", on_shmem3 ? "gds/shmem3" : "another gds");
    }

    /* what the host registered */
    PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_WILDCARD);
    v = get(&proc, KEY_NESTED);
    bad += check_one("job array of values", v, NULL != v && check_nested(v, "job"));
    v = get(&proc, KEY_CPUSET);
    bad += check_one("job cpuset", v, NULL != v && check_cpuset(v, CPUS));
    v = get(&proc, KEY_TOPO);
    bad += check_one("job topology", v, NULL != v && check_topo(v));
    v = get(&proc, KEY_DBUF);
    bad += check_one("job data buffer", v, NULL != v && check_dbuf(v));
    v = get(&proc, KEY_INFOARR);
    bad += check_one("job cpuset in an info array", v, NULL != v && check_infoarr(v));

    /* what each rank commits for its peer on the node */
    snprintf(tag, sizeof(tag), "rank%u", (unsigned) myproc.rank);
    snprintf(cpus, sizeof(cpus), "%u-%u", 4 * (unsigned) myproc.rank,
             4 * (unsigned) myproc.rank + 3);
    load_nested(&val, tag);
    rc = PMIx_Put(PMIX_LOCAL, KEY_NESTED, &val);
    PMIx_Value_destruct(&val);
    if (PMIX_SUCCESS == rc) {
        load_cpuset(&val, cpus);
        rc = PMIx_Put(PMIX_LOCAL, KEY_CPUSET, &val);
        PMIx_Value_destruct(&val);
    }
    if (PMIX_SUCCESS == rc) {
        load_dbuf(&val);
        rc = PMIx_Put(PMIX_LOCAL, KEY_DBUF, &val);
        PMIx_Value_destruct(&val);
    }
    if (PMIX_SUCCESS == rc) {
        load_infoarr(&val);
        rc = PMIx_Put(PMIX_LOCAL, KEY_INFOARR, &val);
        PMIx_Value_destruct(&val);
    }
    if (PMIX_SUCCESS == rc) {
        load_persist(&val);
        rc = PMIx_Put(PMIX_LOCAL, KEY_PERSIST, &val);
        /* the element's value is static: destructing skips it */
        PMIx_Value_destruct(&val);
    }
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Commit();
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_WILDCARD);
        PMIX_INFO_LOAD(&info, PMIX_COLLECT_DATA, &flag, PMIX_BOOL);
        rc = PMIx_Fence(&proc, 1, &info, 1);
        PMIX_INFO_DESTRUCT(&info);
    }
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "  client: put/commit/fence failed: %s\n", PMIx_Error_string(rc));
        PMIx_Finalize(NULL, 0);
        return CLIENT_ERROR;
    }

    peer = (0 == myproc.rank) ? 1 : 0;
    snprintf(peertag, sizeof(peertag), "rank%u", (unsigned) peer);
    snprintf(peercpus, sizeof(peercpus), "%u-%u", 4 * (unsigned) peer, 4 * (unsigned) peer + 3);
    PMIX_LOAD_PROCID(&proc, myproc.nspace, peer);
    v = get(&proc, KEY_NESTED);
    bad += check_one("peer's array of values", v, NULL != v && check_nested(v, peertag));
    v = get(&proc, KEY_CPUSET);
    bad += check_one("peer's cpuset", v, NULL != v && check_cpuset(v, peercpus));
    v = get(&proc, KEY_DBUF);
    bad += check_one("peer's data buffer", v, NULL != v && check_dbuf(v));
    v = get(&proc, KEY_INFOARR);
    bad += check_one("peer's cpuset in an info array", v, NULL != v && check_infoarr(v));
    v = get(&proc, KEY_PERSIST);
    bad += check_one("peer's persistent info", v, NULL != v && check_persist(v));

    /* neither rank may leave while the other still reads */
    PMIX_LOAD_PROCID(&proc, myproc.nspace, PMIX_RANK_WILDCARD);
    PMIx_Fence(&proc, 1, NULL, 0);
    PMIx_Finalize(NULL, 0);
    return (0 == bad) ? CLIENT_OK : CLIENT_CHECK_FAIL;
}

/* ------------------------------------------------------------------ */
/* the server                                                          */
/* ------------------------------------------------------------------ */

static volatile bool regdone = false;
static void regcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    regdone = true;
}

static pmix_status_t fence_nb(const pmix_proc_t procs[], size_t nprocs, const pmix_info_t info[],
                              size_t ninfo, char *data, size_t ndata,
                              pmix_modex_cbfunc_t cbfunc, void *cbdata)
{
    PMIX_HIDE_UNUSED_PARAMS(procs, nprocs, info, ninfo, data, ndata);

    /* every participant is ours, so there is nothing to collect */
    cbfunc(PMIX_SUCCESS, NULL, 0, cbdata, NULL, NULL);
    return PMIX_SUCCESS;
}

static pmix_server_module_t mymodule = {
    .fence_nb = fence_nb
};

#define NINFO 9

static pmix_status_t register_job(void)
{
    pmix_info_t info[NINFO];
    pmix_value_t v;
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_proc_t proc;
    pmix_nspace_t ns;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t nprocs = NPROCS;
    int i;

    rc = PMIx_Load_topology(&topo);
    if (PMIX_SUCCESS != rc || NULL == topo.topology) {
        fprintf(stderr, "no topology: %s\n", PMIx_Error_string(rc));
        return PMIX_ERR_NOT_AVAILABLE;
    }

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0,1", &ppnregex);
    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_JOB_SIZE, &nprocs, PMIX_UINT32);
    PMIX_INFO_LOAD(&info[3], PMIX_MAX_PROCS, &nprocs, PMIX_UINT32);

    load_nested(&v, "job");
    PMIX_INFO_CONSTRUCT(&info[4]);
    PMIX_LOAD_KEY(info[4].key, KEY_NESTED);
    PMIx_Value_xfer(&info[4].value, &v);
    PMIx_Value_destruct(&v);

    load_cpuset(&v, CPUS);
    PMIX_INFO_CONSTRUCT(&info[5]);
    PMIX_LOAD_KEY(info[5].key, KEY_CPUSET);
    PMIx_Value_xfer(&info[5].value, &v);
    PMIx_Value_destruct(&v);

    PMIX_INFO_LOAD(&info[6], KEY_TOPO, &topo, PMIX_TOPO);

    load_dbuf(&v);
    PMIX_INFO_CONSTRUCT(&info[7]);
    PMIX_LOAD_KEY(info[7].key, KEY_DBUF);
    PMIx_Value_xfer(&info[7].value, &v);
    PMIx_Value_destruct(&v);

    load_infoarr(&v);
    PMIX_INFO_CONSTRUCT(&info[8]);
    PMIX_LOAD_KEY(info[8].key, KEY_INFOARR);
    PMIx_Value_xfer(&info[8].value, &v);
    PMIx_Value_destruct(&v);

    PMIX_LOAD_NSPACE(ns, NSPACE);
    rc = PMIx_server_register_nspace(ns, 1, info, NINFO, NULL, NULL);
    for (i = 0; i < NINFO; i++) {
        PMIX_INFO_DESTRUCT(&info[i]);
    }
    PMIx_Topology_destruct(&topo);
    free(noderegex);
    free(ppnregex);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    for (i = 0; i < NPROCS; i++) {
        PMIX_LOAD_PROCID(&proc, NSPACE, (pmix_rank_t) i);
        regdone = false;
        rc = PMIx_server_register_client(&proc, geteuid(), getegid(), NULL, regcbfunc, NULL);
        if (PMIX_OPERATION_SUCCEEDED != rc && PMIX_SUCCESS != rc) {
            return rc;
        }
        if (PMIX_SUCCESS == rc) {
            for (int w = 0; w < 400 && !regdone; w++) {
                usleep(50000);
            }
        }
    }
    return PMIX_SUCCESS;
}

int main(int argc, char **argv)
{
    pmix_info_t sinfo;
    pmix_proc_t proc;
    pmix_status_t rc;
    char **client_env = NULL;
    char *client_argv[3];
    pid_t child[NPROCS];
    int k, status;
    bool flag = true;

    setvbuf(stdout, NULL, _IOLBF, 0);

    if (1 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client();
    }

    fprintf(stdout, "=== every value type reaches a client through its segments ===\n");

    PMIX_INFO_LOAD(&sinfo, PMIX_SERVER_TOOL_SUPPORT, &flag, PMIX_BOOL);
    rc = PMIx_server_init(&mymodule, &sinfo, 1);
    PMIX_INFO_DESTRUCT(&sinfo);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    rc = register_job();
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register the job: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return (PMIX_ERR_NOT_AVAILABLE == rc) ? 77 : 1;
    }

    /* Seed the child's environment with our own first - see the note in
     * event_forward.c: without it the child runs against the INSTALLED
     * PMIx rather than the one under test. */
    client_env = PMIx_Argv_copy(environ);
    for (k = 0; k < NPROCS; k++) {
        char **kenv;

        PMIX_LOAD_PROCID(&proc, NSPACE, (pmix_rank_t) k);
        kenv = PMIx_Argv_copy(client_env);
        rc = PMIx_server_setup_fork(&proc, &kenv);
        if (PMIX_SUCCESS != rc) {
            fprintf(stderr, "PMIx_server_setup_fork failed: %s\n", PMIx_Error_string(rc));
            PMIx_Argv_free(kenv);
            return 1;
        }
        child[k] = fork();
        if (0 > child[k]) {
            fprintf(stderr, "fork() failed\n");
            return 1;
        }
        if (0 == child[k]) {
            /* exec rather than run in the fork: this process has an
             * initialized PMIx server in it */
            client_argv[0] = argv[0];
            client_argv[1] = (char *) "client";
            client_argv[2] = NULL;
            execve(argv[0], client_argv, kenv);
            fprintf(stderr, "exec of %s failed\n", argv[0]);
            _exit(127);
        }
        PMIx_Argv_free(kenv);
    }
    PMIx_Argv_free(client_env);

    for (k = 0; k < NPROCS; k++) {
        char what[128];

        snprintf(what, sizeof(what), "rank %d reads every value as it was stored", k);
        if (0 > waitpid(child[k], &status, 0)) {
            report(what, false);
            continue;
        }
        if (WIFSIGNALED(status)) {
            fprintf(stdout, "        (rank %d died on signal %d)\n", k, WTERMSIG(status));
        } else if (WIFEXITED(status) && CLIENT_OK != WEXITSTATUS(status)) {
            fprintf(stdout, "        (rank %d exited %d)\n", k, WEXITSTATUS(status));
        }
        report(what, WIFEXITED(status) && CLIENT_OK == WEXITSTATUS(status));
    }

    PMIx_server_finalize();
    fprintf(stdout, "\nResults: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
