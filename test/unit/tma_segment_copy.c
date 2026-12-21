/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Copying a value into an allocator's memory, and back out of it.
 *
 * gds/shmem3 copies every value it shares into a segment through the
 * segment's allocator (pmix_bfrops_base_tma_copy_value), and every reader
 * copies it back out to its own heap (PMIx_Value_xfer). Two things have to
 * hold for that to work, at every depth a value can nest:
 *
 *   1. Everything the stored copy reaches is inside the allocator's
 *      memory. A reader maps the segment at the address the server wrote
 *      it, and a pointer anywhere else is an address in the server.
 *   2. Copying out only reads the stored copy. A reader maps the segment
 *      read-only.
 *
 * This test stores each payload that has ever broken one of those -
 * strings, bytes and nested arrays inside an array of values; a cpuset; a
 * topology, with its I/O objects; a data buffer, partly unpacked - in
 * every container a value can sit in, through a bump allocator over one
 * mmap'd region. It then walks every pointer the stored copy reaches and
 * checks it lies in the region, makes the region read-only, copies the
 * value back out and compares the payload with the original.
 *
 * Exit 0 if all tests pass, 1 otherwise, 77 if there is no topology.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"
#include "src/hwloc/pmix_hwloc.h"

#include <hwloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static pmix_server_module_t mymodule = {
    .client_connected = NULL
};

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        npass++;
    } else {
        fprintf(stdout, "  FAIL: %s\n", name);
        nfail++;
    }
}

/* ------------------------------------------------------------------
 * A bump allocator over one region, standing in for a segment's
 * ------------------------------------------------------------------ */

#define REGION_SIZE (64u * 1024u * 1024u)

static char *region = NULL;
static size_t region_used = 0;
/* where the allocator stops: lowered to stand in for a full segment */
static size_t region_cap = REGION_SIZE;

typedef struct {
    size_t size;
    size_t pad;
} blkhdr_t;

static void *r_malloc(pmix_tma_t *tma, size_t size)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    size_t need = (sizeof(blkhdr_t) + size + 15u) & ~(size_t) 15u;
    if (region_cap - region_used < need) {
        return NULL;
    }
    blkhdr_t *h = (blkhdr_t *) (region + region_used);
    region_used += need;
    h->size = size;
    return h + 1;
}

static void *r_calloc(pmix_tma_t *tma, size_t n, size_t size)
{
    void *p = r_malloc(tma, n * size);
    if (NULL != p) {
        memset(p, 0, n * size);
    }
    return p;
}

static void *r_realloc(pmix_tma_t *tma, void *ptr, size_t size)
{
    void *p = r_malloc(tma, size);
    if (NULL != p && NULL != ptr) {
        size_t old = ((blkhdr_t *) ptr - 1)->size;
        memcpy(p, ptr, (old < size) ? old : size);
    }
    return p;
}

static char *r_strdup(pmix_tma_t *tma, const char *s)
{
    size_t len = strlen(s) + 1;
    char *p = r_malloc(tma, len);
    if (NULL != p) {
        memcpy(p, s, len);
    }
    return p;
}

static void r_free(pmix_tma_t *tma, void *ptr)
{
    PMIX_HIDE_UNUSED_PARAMS(tma, ptr);
}

static pmix_tma_t rtma = {
    .tma_malloc = r_malloc,
    .tma_calloc = r_calloc,
    .tma_realloc = r_realloc,
    .tma_strdup = r_strdup,
    .tma_free = r_free,
    .data_context = NULL,
    .data_ptr = NULL
};

/* ------------------------------------------------------------------
 * Walking everything a stored value reaches
 * ------------------------------------------------------------------ */

static int nstray;      // pointers found outside the region
static int nlive;       // hwloc objects stored live rather than flat

static void chk(const void *p)
{
    if (NULL == p) {
        return;
    }
    if ((const char *) p < region || (const char *) p >= region + REGION_SIZE) {
        nstray++;
    }
}

static void chk_argv(char **argv)
{
    chk(argv);
    if (NULL != argv) {
        for (size_t n = 0; NULL != argv[n]; n++) {
            chk(argv[n]);
        }
    }
}

static void walk_value(const pmix_value_t *v);

static void walk_cpuset(const pmix_cpuset_t *c)
{
    chk(c->source);
    chk(c->bitmap);
    if (NULL == c->source || 0 != strcmp(c->source, PMIX_HWLOC_FLAT_SOURCE)) {
        nlive++;
    }
}

static void walk_topo(const pmix_topology_t *t)
{
    chk(t->source);
    chk(t->topology);
    if (NULL == t->source || 0 != strcmp(t->source, PMIX_HWLOC_FLAT_SOURCE)) {
        nlive++;
    }
}

static void walk_dbuf(const pmix_data_buffer_t *b)
{
    chk(b->base_ptr);
    chk(b->pack_ptr);
    chk(b->unpack_ptr);
}

static void walk_infos(const pmix_info_t *info, size_t n)
{
    chk(info);
    for (size_t m = 0; NULL != info && m < n; m++) {
        walk_value(&info[m].value);
    }
}

static void walk_darray(const pmix_data_array_t *d)
{
    chk(d->array);
    if (NULL == d->array) {
        return;
    }
    for (size_t n = 0; n < d->size; n++) {
        switch (d->type) {
        case PMIX_VALUE:
            walk_value(&((pmix_value_t *) d->array)[n]);
            break;
        case PMIX_INFO:
            walk_value(&((pmix_info_t *) d->array)[n].value);
            break;
        case PMIX_KVAL: {
            const pmix_kval_t *k = &((pmix_kval_t *) d->array)[n];
            chk(k->key);
            chk(k->value);
            if (NULL != k->value) {
                walk_value(k->value);
            }
            break;
        }
        case PMIX_APP: {
            const pmix_app_t *a = &((pmix_app_t *) d->array)[n];
            chk(a->cmd);
            chk_argv(a->argv);
            chk_argv(a->env);
            chk(a->cwd);
            walk_infos(a->info, a->ninfo);
            break;
        }
        case PMIX_PDATA:
            walk_value(&((pmix_pdata_t *) d->array)[n].value);
            break;
        case PMIX_QUERY: {
            const pmix_query_t *q = &((pmix_query_t *) d->array)[n];
            chk_argv(q->keys);
            walk_infos(q->qualifiers, q->nqual);
            break;
        }
        case PMIX_DATA_ARRAY:
            walk_darray(&((pmix_data_array_t *) d->array)[n]);
            break;
        case PMIX_STRING:
            chk(((char **) d->array)[n]);
            break;
        case PMIX_BYTE_OBJECT:
            chk(((pmix_byte_object_t *) d->array)[n].bytes);
            break;
        case PMIX_PROC_CPUSET:
            walk_cpuset(&((pmix_cpuset_t *) d->array)[n]);
            break;
        case PMIX_TOPO:
            walk_topo(&((pmix_topology_t *) d->array)[n]);
            break;
        case PMIX_DATA_BUFFER:
            walk_dbuf(&((pmix_data_buffer_t *) d->array)[n]);
            break;
        default:
            break;
        }
    }
}

static void walk_value(const pmix_value_t *v)
{
    switch (v->type) {
    case PMIX_STRING:
        chk(v->data.string);
        break;
    case PMIX_BYTE_OBJECT:
        chk(v->data.bo.bytes);
        break;
    case PMIX_DATA_ARRAY:
        chk(v->data.darray);
        if (NULL != v->data.darray) {
            walk_darray(v->data.darray);
        }
        break;
    case PMIX_PROC_CPUSET:
        chk(v->data.cpuset);
        if (NULL != v->data.cpuset) {
            walk_cpuset(v->data.cpuset);
        }
        break;
    case PMIX_TOPO:
        chk(v->data.topo);
        if (NULL != v->data.topo) {
            walk_topo(v->data.topo);
        }
        break;
    case PMIX_DATA_BUFFER:
        chk(v->data.dbuf);
        if (NULL != v->data.dbuf) {
            walk_dbuf(v->data.dbuf);
        }
        break;
    case PMIX_POINTER:
        /* never stored: it means nothing to a reader */
        if (NULL != v->data.ptr) {
            nstray++;
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------
 * Containers: put a payload in one, and find it again
 * ------------------------------------------------------------------ */

typedef enum {
    C_TOP,      // the payload itself
    C_VALUE,    // array of values
    C_INFO,     // array of info
    C_KVAL,     // array of kvals
    C_APP,      // an app's info
    C_PDATA,    // array of pdata
    C_QUERY,    // a query's qualifiers
    C_NESTED,   // an array of arrays, holding an array of values
    C_DIRECT,   // an array of the payload's own type
    C_COUNT
} container_t;

static const char *cname[C_COUNT] = {
    "top level", "value array", "info array", "kval array", "app info",
    "pdata array", "query qualifiers", "array of arrays", "array of the type"
};

static pmix_data_array_t *value_array(const pmix_value_t *payload)
{
    pmix_data_array_t *d = PMIx_Data_array_create(1, PMIX_VALUE);
    PMIx_Value_xfer(&((pmix_value_t *) d->array)[0], payload);
    return d;
}

/* An array of the payload's own type, one element: the payload's own
 * datum, copied. Only the three types whose elements are structs. */
static pmix_data_array_t *direct_array(const pmix_value_t *payload)
{
    pmix_data_array_t *d = PMIx_Data_array_create(1, payload->type);
    switch (payload->type) {
    case PMIX_PROC_CPUSET:
        pmix_hwloc_copy_cpuset(&((pmix_cpuset_t *) d->array)[0], payload->data.cpuset);
        break;
    case PMIX_TOPO:
        pmix_hwloc_copy_topology(&((pmix_topology_t *) d->array)[0], payload->data.topo);
        break;
    case PMIX_DATA_BUFFER:
        PMIx_Data_copy_payload(&((pmix_data_buffer_t *) d->array)[0], payload->data.dbuf);
        break;
    default:
        PMIx_Data_array_free(d);
        return NULL;
    }
    return d;
}

static int wrap(container_t c, const pmix_value_t *payload, pmix_value_t *out)
{
    pmix_data_array_t *d = NULL;

    PMIx_Value_construct(out);
    switch (c) {
    case C_TOP:
        return (PMIX_SUCCESS == PMIx_Value_xfer(out, payload)) ? 0 : -1;
    case C_VALUE:
        d = value_array(payload);
        break;
    case C_INFO: {
        d = PMIx_Data_array_create(1, PMIX_INFO);
        pmix_info_t *i = (pmix_info_t *) d->array;
        PMIX_LOAD_KEY(i[0].key, "test.key");
        PMIx_Value_xfer(&i[0].value, payload);
        break;
    }
    case C_KVAL: {
        d = PMIx_Data_array_create(1, PMIX_KVAL);
        pmix_kval_t *k = (pmix_kval_t *) d->array;
        k[0].key = strdup("test.key");
        k[0].value = PMIx_Value_create(1);
        PMIx_Value_xfer(k[0].value, payload);
        break;
    }
    case C_APP: {
        d = PMIx_Data_array_create(1, PMIX_APP);
        pmix_app_t *a = (pmix_app_t *) d->array;
        a[0].cmd = strdup("app");
        a[0].info = PMIx_Info_create(1);
        a[0].ninfo = 1;
        PMIX_LOAD_KEY(a[0].info[0].key, "test.key");
        PMIx_Value_xfer(&a[0].info[0].value, payload);
        break;
    }
    case C_PDATA: {
        d = PMIx_Data_array_create(1, PMIX_PDATA);
        pmix_pdata_t *p = (pmix_pdata_t *) d->array;
        PMIx_Load_procid(&p[0].proc, "test.ns", 0);
        PMIX_LOAD_KEY(p[0].key, "test.key");
        PMIx_Value_xfer(&p[0].value, payload);
        break;
    }
    case C_QUERY: {
        d = PMIx_Data_array_create(1, PMIX_QUERY);
        pmix_query_t *q = (pmix_query_t *) d->array;
        PMIx_Argv_append_nosize(&q[0].keys, "test.key");
        q[0].qualifiers = PMIx_Info_create(1);
        q[0].nqual = 1;
        PMIX_LOAD_KEY(q[0].qualifiers[0].key, "test.key");
        PMIx_Value_xfer(&q[0].qualifiers[0].value, payload);
        break;
    }
    case C_NESTED: {
        pmix_data_array_t *inner = value_array(payload);
        d = PMIx_Data_array_create(1, PMIX_DATA_ARRAY);
        ((pmix_data_array_t *) d->array)[0] = *inner;
        free(inner);
        break;
    }
    case C_DIRECT:
        d = direct_array(payload);
        if (NULL == d) {
            return 1; // not applicable
        }
        break;
    default:
        return -1;
    }
    out->type = PMIX_DATA_ARRAY;
    out->data.darray = d;
    return 0;
}

/* Where wrap() put the payload: a pointer to it inside v. For C_DIRECT
 * the element is not a pmix_value_t, so the caller compares it through
 * a value it builds around it (see direct_view). */
static const pmix_value_t *unwrap(container_t c, const pmix_value_t *v)
{
    const pmix_data_array_t *d = v->data.darray;

    if (C_TOP == c) {
        return v;
    }
    if (PMIX_DATA_ARRAY != v->type || NULL == d || NULL == d->array || 1 != d->size) {
        return NULL;
    }
    switch (c) {
    case C_VALUE:
        return &((pmix_value_t *) d->array)[0];
    case C_INFO:
        return &((pmix_info_t *) d->array)[0].value;
    case C_KVAL:
        return ((pmix_kval_t *) d->array)[0].value;
    case C_APP:
        return (1 == ((pmix_app_t *) d->array)[0].ninfo)
                   ? &((pmix_app_t *) d->array)[0].info[0].value : NULL;
    case C_PDATA:
        return &((pmix_pdata_t *) d->array)[0].value;
    case C_QUERY:
        return (1 == ((pmix_query_t *) d->array)[0].nqual)
                   ? &((pmix_query_t *) d->array)[0].qualifiers[0].value : NULL;
    case C_NESTED: {
        const pmix_data_array_t *inner = &((pmix_data_array_t *) d->array)[0];
        return (PMIX_VALUE == inner->type && 1 == inner->size)
                   ? &((pmix_value_t *) inner->array)[0] : NULL;
    }
    default:
        return NULL;
    }
}

/* A value whose datum is the one element of a C_DIRECT array - a view,
 * not a copy, so it must not be destructed */
static int direct_view(const pmix_value_t *v, pmix_value_t *view)
{
    const pmix_data_array_t *d = v->data.darray;

    if (PMIX_DATA_ARRAY != v->type || NULL == d || NULL == d->array || 1 != d->size) {
        return -1;
    }
    PMIx_Value_construct(view);
    view->type = d->type;
    switch (d->type) {
    case PMIX_PROC_CPUSET:
        view->data.cpuset = (pmix_cpuset_t *) d->array;
        return 0;
    case PMIX_TOPO:
        view->data.topo = (pmix_topology_t *) d->array;
        return 0;
    case PMIX_DATA_BUFFER:
        view->data.dbuf = (pmix_data_buffer_t *) d->array;
        return 0;
    default:
        return -1;
    }
}

/* ------------------------------------------------------------------
 * Comparing a payload with what came back
 * ------------------------------------------------------------------ */

static int topo_shape_equal(hwloc_topology_t a, hwloc_topology_t b)
{
    int depth = hwloc_topology_get_depth(a);
    static const hwloc_obj_type_t special[] = {
        HWLOC_OBJ_BRIDGE, HWLOC_OBJ_PCI_DEVICE, HWLOC_OBJ_OS_DEVICE, HWLOC_OBJ_MISC
    };

    if (depth != hwloc_topology_get_depth(b)) {
        return 0;
    }
    for (int i = 0; i < depth; i++) {
        if (hwloc_get_nbobjs_by_depth(a, i) != hwloc_get_nbobjs_by_depth(b, i)) {
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
        if (hwloc_get_nbobjs_by_type(a, special[i]) != hwloc_get_nbobjs_by_type(b, special[i])) {
            return 0;
        }
    }
    return 1;
}

static int dbuf_equal(const pmix_data_buffer_t *a, const pmix_data_buffer_t *b)
{
    size_t la = (NULL == a->unpack_ptr) ? 0 : (size_t) (a->pack_ptr - a->unpack_ptr);
    size_t lb = (NULL == b->unpack_ptr) ? 0 : (size_t) (b->pack_ptr - b->unpack_ptr);
    return la == lb && (0 == la || 0 == memcmp(a->unpack_ptr, b->unpack_ptr, la));
}

static int payload_equal(const pmix_value_t *orig, const pmix_value_t *got);

/* PMIx_Value_compare does not compare an array of values, so walk the
 * arrays this test builds: values, and strings */
static int darray_equal(const pmix_data_array_t *a, const pmix_data_array_t *b)
{
    if (NULL == a || NULL == b || a->type != b->type || a->size != b->size) {
        return 0;
    }
    for (size_t n = 0; n < a->size; n++) {
        switch (a->type) {
        case PMIX_VALUE:
            if (!payload_equal(&((pmix_value_t *) a->array)[n],
                               &((pmix_value_t *) b->array)[n])) {
                return 0;
            }
            break;
        case PMIX_STRING:
            if (0 != strcmp(((char **) a->array)[n], ((char **) b->array)[n])) {
                return 0;
            }
            break;
        case PMIX_INFO:
            if (!PMIx_Check_key(((pmix_info_t *) a->array)[n].key,
                                ((pmix_info_t *) b->array)[n].key) ||
                !payload_equal(&((pmix_info_t *) a->array)[n].value,
                               &((pmix_info_t *) b->array)[n].value)) {
                return 0;
            }
            break;
        default:
            return 0;
        }
    }
    return 1;
}

/* What a reader got for a topology before segments held one: the
 * topology packed by its server and unpacked by the reader. A topology
 * read from a segment has to be that one. */
static int unpacked_topo(const pmix_topology_t *orig, pmix_topology_t *out)
{
    pmix_data_buffer_t buf;
    int32_t cnt = 1;
    pmix_status_t rc;

    /* both take an array of topologies, not an array of pointers */
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, (void *) orig, 1, PMIX_TOPO);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, out, &cnt, PMIX_TOPO);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    return (PMIX_SUCCESS == rc) ? 0 : -1;
}

static int payload_equal(const pmix_value_t *orig, const pmix_value_t *got)
{
    if (NULL == got || orig->type != got->type) {
        return 0;
    }
    switch (orig->type) {
    case PMIX_PROC_CPUSET:
        if (NULL == got->data.cpuset || NULL == got->data.cpuset->source ||
            0 != strcmp("hwloc", got->data.cpuset->source)) {
            return 0;
        }
        if (NULL == orig->data.cpuset->bitmap || NULL == got->data.cpuset->bitmap) {
            /* a process that is not bound */
            return orig->data.cpuset->bitmap == got->data.cpuset->bitmap;
        }
        return hwloc_bitmap_isequal(orig->data.cpuset->bitmap, got->data.cpuset->bitmap);
    case PMIX_TOPO: {
        pmix_topology_t ref = PMIX_TOPOLOGY_STATIC_INIT;
        int same;

        if (NULL == got->data.topo || NULL == got->data.topo->source ||
            0 != strcmp("hwloc", got->data.topo->source)) {
            return 0;
        }
        if (NULL == orig->data.topo->topology || NULL == got->data.topo->topology) {
            return orig->data.topo->topology == got->data.topo->topology;
        }
        if (0 != unpacked_topo(orig->data.topo, &ref) || NULL == ref.topology) {
            fprintf(stdout, "    could not pack and unpack the original\n");
            PMIx_Topology_destruct(&ref);
            return 0;
        }
        same = topo_shape_equal(ref.topology, got->data.topo->topology);
        if (!same) {
            fprintf(stdout, "    topology shape differs\n");
        } else {
            /* the printed trees, support included */
            char *pa = pmix_hwloc_print_topology(&ref);
            char *pb = pmix_hwloc_print_topology(got->data.topo);
            same = (NULL != pa && NULL != pb && 0 == strcmp(pa, pb));
            free(pa);
            free(pb);
            if (!same) {
                fprintf(stdout, "    topology prints differently\n");
            }
        }
        PMIx_Topology_destruct(&ref);
        return same;
    }
    case PMIX_DATA_BUFFER:
        return NULL != got->data.dbuf && dbuf_equal(orig->data.dbuf, got->data.dbuf);
    case PMIX_DATA_ARRAY:
        if (NULL != orig->data.darray && PMIX_POINTER == orig->data.darray->type) {
            /* stored with no elements */
            return NULL != got->data.darray && PMIX_POINTER == got->data.darray->type &&
                   0 == got->data.darray->size;
        }
        return darray_equal(orig->data.darray, got->data.darray);
    case PMIX_POINTER:
        return NULL == got->data.ptr;
    default:
        return PMIX_EQUAL == PMIx_Value_compare((pmix_value_t *) orig, (pmix_value_t *) got);
    }
}

/* ------------------------------------------------------------------
 * One case: wrap, store, walk, protect, copy out, compare
 * ------------------------------------------------------------------ */

static void run_case(const char *pname, const pmix_value_t *payload, container_t c)
{
    char name[256];
    pmix_value_t src, *stored = NULL, out;
    const pmix_value_t *got;
    pmix_value_t view;
    pmix_status_t rc;
    int w;

    w = wrap(c, payload, &src);
    if (0 < w) {
        return; // container does not apply to this payload
    }
    snprintf(name, sizeof(name), "%s in %s", pname, cname[c]);
    if (0 > w) {
        report(name, 0);
        return;
    }
    region_used = 0;
    if (0 != mprotect(region, REGION_SIZE, PROT_READ | PROT_WRITE)) {
        report(name, 0);
        PMIx_Value_destruct(&src);
        return;
    }
    rc = pmix_bfrops_base_tma_copy_value(&stored, &src, PMIX_VALUE, &rtma);
    if (PMIX_SUCCESS != rc || NULL == stored) {
        fprintf(stdout, "    store: %s\n", PMIx_Error_string(rc));
        report(name, 0);
        PMIx_Value_destruct(&src);
        return;
    }

    nstray = 0;
    nlive = 0;
    chk(stored);
    walk_value(stored);
    if (0 != nstray || 0 != nlive) {
        fprintf(stdout, "    %d pointer(s) outside the region, %d hwloc object(s) stored live\n",
                nstray, nlive);
    }

    /* a reader maps it read-only: copying out must not write it */
    mprotect(region, REGION_SIZE, PROT_READ);
    PMIx_Value_construct(&out);
    rc = PMIx_Value_xfer(&out, stored);
    mprotect(region, REGION_SIZE, PROT_READ | PROT_WRITE);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    copy out: %s\n", PMIx_Error_string(rc));
        report(name, 0);
        PMIx_Value_destruct(&src);
        return;
    }

    if (C_DIRECT == c) {
        got = (0 == direct_view(&out, &view)) ? &view : NULL;
    } else {
        got = unwrap(c, &out);
    }
    report(name, 0 == nstray && 0 == nlive && payload_equal(payload, got));

    PMIx_Value_destruct(&out);
    PMIx_Value_destruct(&src);
}

static void run_payload(const char *pname, const pmix_value_t *payload)
{
    for (int c = 0; c < C_COUNT; c++) {
        run_case(pname, payload, (container_t) c);
    }
}

/* A cpuset or topology need not name its source: one that does not is
 * hwloc's. */
static void drop_source(pmix_value_t *v)
{
    char **src = (PMIX_PROC_CPUSET == v->type) ? &v->data.cpuset->source
                                                : &v->data.topo->source;
    free(*src);
    *src = NULL;
}

/* ------------------------------------------------------------------
 * The payloads
 * ------------------------------------------------------------------ */

/* The shape of the original fault: an array of values whose elements
 * hold their own heap data - a string, bytes and an array of strings */
static void payload_value_array(pmix_value_t *v)
{
    pmix_data_array_t *d = PMIx_Data_array_create(3, PMIX_VALUE);
    pmix_value_t *e = (pmix_value_t *) d->array;
    pmix_byte_object_t bo = {.bytes = "0123456789", .size = 10};
    pmix_data_array_t *strs = PMIx_Data_array_create(2, PMIX_STRING);

    PMIx_Value_load(&e[0], "a string", PMIX_STRING);
    PMIx_Value_load(&e[1], &bo, PMIX_BYTE_OBJECT);
    ((char **) strs->array)[0] = strdup("one");
    ((char **) strs->array)[1] = strdup("two");
    e[2].type = PMIX_DATA_ARRAY;
    e[2].data.darray = strs;

    PMIx_Value_construct(v);
    v->type = PMIX_DATA_ARRAY;
    v->data.darray = d;
}

static void payload_cpuset(pmix_value_t *v, const char *list)
{
    pmix_cpuset_t *c = (pmix_cpuset_t *) calloc(1, sizeof(*c));
    c->source = strdup("hwloc");
    c->bitmap = hwloc_bitmap_alloc();
    hwloc_bitmap_list_sscanf(c->bitmap, list);
    PMIx_Value_construct(v);
    v->type = PMIX_PROC_CPUSET;
    v->data.cpuset = c;
}

/* A process that is not bound: what unpack makes of a NULL cpu list */
static void payload_unbound_cpuset(pmix_value_t *v)
{
    pmix_cpuset_t *c = (pmix_cpuset_t *) calloc(1, sizeof(*c));
    c->source = strdup("hwloc");
    PMIx_Value_construct(v);
    v->type = PMIX_PROC_CPUSET;
    v->data.cpuset = c;
}

/* An array of info whose element says its value is not its own:
 * PMIX_INFO_PERSISTENT. A copy into a segment cannot share it. */
static void payload_persistent_info(pmix_value_t *v)
{
    static char shared[] = "not copied by a heap copy";
    pmix_data_array_t *d = PMIx_Data_array_create(1, PMIX_INFO);
    pmix_info_t *i = (pmix_info_t *) d->array;

    PMIX_LOAD_KEY(i[0].key, "tma.persist");
    i[0].value.type = PMIX_STRING;
    i[0].value.data.string = shared;
    i[0].flags |= PMIX_INFO_PERSISTENT;
    PMIx_Value_construct(v);
    v->type = PMIX_DATA_ARRAY;
    v->data.darray = d;
}

static int payload_topo_file(pmix_value_t *v, const char *path)
{
    hwloc_topology_t t;
    pmix_topology_t *p;

    if (0 != hwloc_topology_init(&t)) {
        return -1;
    }
    if (0 != hwloc_topology_set_xml(t, path) ||
        0 != hwloc_topology_set_all_types_filter(t, HWLOC_TYPE_FILTER_KEEP_ALL) ||
        0 != hwloc_topology_load(t)) {
        hwloc_topology_destroy(t);
        return -1;
    }
    p = (pmix_topology_t *) calloc(1, sizeof(*p));
    p->source = strdup("hwloc");
    p->topology = t;
    PMIx_Value_construct(v);
    v->type = PMIX_TOPO;
    v->data.topo = p;
    return 0;
}

static void payload_empty_topo(pmix_value_t *v)
{
    pmix_topology_t *p = (pmix_topology_t *) calloc(1, sizeof(*p));
    p->source = strdup("hwloc");
    PMIx_Value_construct(v);
    v->type = PMIX_TOPO;
    v->data.topo = p;
}

/* A data buffer with one value already read from it: what is copied is
 * what is left to read */
static void payload_dbuf(pmix_value_t *v)
{
    pmix_data_buffer_t *b = PMIx_Data_buffer_create();
    int32_t i = 42, j;
    char *s = "a packed string";
    int32_t cnt = 1;

    PMIx_Data_pack(NULL, b, &i, 1, PMIX_INT32);
    PMIx_Data_pack(NULL, b, &s, 1, PMIX_STRING);
    PMIx_Data_pack(NULL, b, &i, 1, PMIX_INT32);
    PMIx_Data_unpack(NULL, b, &j, &cnt, PMIX_INT32);
    PMIx_Value_construct(v);
    v->type = PMIX_DATA_BUFFER;
    v->data.dbuf = b;
}

/* A geometry, copied through an allocator that runs out of room at
 * every point short of what the copy needs. Each attempt must fail
 * cleanly, and the copy must succeed once there is room. The copy used
 * to write through the coordinate array without checking that it had
 * been allocated, and to give a partly built copy back with the heap's
 * free() - both fatal when the allocator is a segment's. */
static void run_geometry_cutoffs(void)
{
    uint32_t c0[3] = {1, 2, 3}, c1[2] = {4, 5};
    pmix_coord_t coords[2];
    pmix_geometry_t geo;
    pmix_value_t src, *out;
    pmix_status_t rc;
    size_t need, cut;
    bool clean = true;

    memset(coords, 0, sizeof(coords));
    coords[0].view = PMIX_COORD_LOGICAL_VIEW;
    coords[0].coord = c0;
    coords[0].dims = 3;
    coords[1].view = PMIX_COORD_PHYSICAL_VIEW;
    coords[1].coord = c1;
    coords[1].dims = 2;
    memset(&geo, 0, sizeof(geo));
    geo.fabric = 7;
    geo.uuid = (char *) "fabric-uuid";
    geo.osname = (char *) "fab0";
    geo.coordinates = coords;
    geo.ncoords = 2;
    PMIx_Value_construct(&src);
    src.type = PMIX_GEOMETRY;
    src.data.geometry = &geo;

    /* how much a whole copy takes */
    region_used = 0;
    region_cap = REGION_SIZE;
    out = NULL;
    rc = pmix_bfrops_base_tma_copy_value(&out, &src, PMIX_VALUE, &rtma);
    need = region_used;
    report("geometry: copies with room to spare", PMIX_SUCCESS == rc && NULL != out);

    for (cut = 0; cut < need; cut++) {
        region_used = 0;
        region_cap = cut;
        out = NULL;
        rc = pmix_bfrops_base_tma_copy_value(&out, &src, PMIX_VALUE, &rtma);
        if (PMIX_SUCCESS == rc) {
            clean = false;
            fprintf(stdout, "        (copied in %zu of the %zu bytes it took)\n", cut, need);
        }
    }
    report("geometry: every copy short of room fails, without a fault", clean);

    region_used = 0;
    region_cap = need;
    out = NULL;
    rc = pmix_bfrops_base_tma_copy_value(&out, &src, PMIX_VALUE, &rtma);
    report("geometry: copies with exactly the room it takes", PMIX_SUCCESS == rc && NULL != out);

    region_used = 0;
    region_cap = REGION_SIZE;
    src.data.geometry = NULL;
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_value_t v;
    pmix_topology_t local = PMIX_TOPOLOGY_STATIC_INIT;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    /* a case that faults should still say which one it was */
    setvbuf(stdout, NULL, _IONBF, 0);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }
    region = mmap(NULL, REGION_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (MAP_FAILED == region) {
        fprintf(stderr, "mmap failed\n");
        PMIx_server_finalize();
        return 1;
    }

    /* an object built in the region records the allocator's number */
    rc = pmix_tma_register(&rtma);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not register the allocator: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }

    fprintf(stdout, "\n=== copying values into an allocator and back ===\n\n");

    payload_value_array(&v);
    run_payload("array of values", &v);
    PMIx_Value_destruct(&v);

    payload_cpuset(&v, "0-3,8,12-15");
    run_payload("cpuset", &v);
    PMIx_Value_destruct(&v);

    payload_cpuset(&v, "");
    run_payload("empty cpuset", &v);
    PMIx_Value_destruct(&v);

    payload_cpuset(&v, "4-");
    run_payload("infinite cpuset", &v);
    PMIx_Value_destruct(&v);

    payload_unbound_cpuset(&v);
    run_payload("unbound cpuset", &v);
    PMIx_Value_destruct(&v);

    /* pack takes a NULL source as hwloc's, and so does a copy into a
     * segment */
    payload_cpuset(&v, "1,3,5");
    drop_source(&v);
    run_payload("cpuset with no source", &v);
    PMIx_Value_destruct(&v);

    /* and so is one that names another source */
    payload_cpuset(&v, "2,4");
    free(v.data.cpuset->source);
    v.data.cpuset->source = strdup("other");
    run_payload("cpuset naming another source", &v);
    PMIx_Value_destruct(&v);

    payload_dbuf(&v);
    run_payload("data buffer", &v);
    PMIx_Value_destruct(&v);

    PMIx_Value_construct(&v);
    v.type = PMIX_POINTER;
    v.data.ptr = &local;
    run_payload("pointer", &v);
    PMIx_Value_destruct(&v);

    PMIx_Value_construct(&v);
    v.type = PMIX_DATA_ARRAY;
    v.data.darray = PMIx_Data_array_create(2, PMIX_POINTER);
    ((void **) v.data.darray->array)[0] = &local;
    ((void **) v.data.darray->array)[1] = &local;
    run_payload("array of pointers", &v);
    PMIx_Value_destruct(&v);

    payload_empty_topo(&v);
    run_payload("empty topology", &v);
    PMIx_Value_destruct(&v);

    /* PMIX_TOPOLOGY_STATIC_INIT: no source and no topology */
    payload_empty_topo(&v);
    drop_source(&v);
    run_payload("empty topology with no source", &v);
    PMIx_Value_destruct(&v);

    payload_persistent_info(&v);
    run_payload("persistent info", &v);
    /* the value is not the array's to release */
    ((pmix_info_t *) v.data.darray->array)[0].value.type = PMIX_UNDEF;
    PMIx_Value_destruct(&v);

    /* the machine's own: what a host hands a server */
    rc = PMIx_Load_topology(&local);
    if (PMIX_SUCCESS == rc && NULL != local.topology) {
        PMIx_Value_construct(&v);
        v.type = PMIX_TOPO;
        v.data.topo = &local;
        run_payload("local topology", &v);
        v.data.topo = NULL;
        PMIx_Topology_destruct(&local);
    } else {
        fprintf(stdout, "  SKIP: no local topology (%s)\n", PMIx_Error_string(rc));
    }

#ifdef PMIX_TEST_TOPO_DIR
    /* one with GPUs, NICs and the bridges above them: a reader gets what
     * unpack keeps of them */
    {
        char path[2048];
        snprintf(path, sizeof(path), "%s/%s", PMIX_TEST_TOPO_DIR, "intel-4gpu.xml");
        if (0 == payload_topo_file(&v, path)) {
            run_payload("topology with I/O objects", &v);
            drop_source(&v);
            run_payload("topology with no source", &v);
            v.data.topo->source = strdup("other");
            run_payload("topology naming another source", &v);
            PMIx_Value_destruct(&v);
        } else {
            fprintf(stdout, "  SKIP: could not load %s\n", path);
        }
    }
#endif

    run_geometry_cutoffs();

    munmap(region, REGION_SIZE);
    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);
    PMIx_server_finalize();
    return (nfail > 0) ? 1 : 0;
}
