/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the bfrops data-array machinery.
 *
 * A pmix_data_array_t is described on the wire by an element type and a
 * count, and every one of the four bfrops operations - construct/destruct,
 * pack, unpack, copy - has to agree on what an element of that type is.
 * They have not always agreed: a type could be packable but not
 * constructible (so it never unpacked), or constructible at one width and
 * copied at another (so copying it read past the block). This test walks
 * the whole registered type table and holds those four operations against
 * each other, which is the only way that class of mismatch shows up.
 *
 * One type is the exception to "the count survives the round trip": a
 * pointer means nothing outside the process that packed it, so an array
 * of PMIX_POINTER carries no values and unpacks with no elements.
 *
 * It also covers two specific wire behaviours that a per-type sweep does
 * not reach: an array whose element type is PMIX_UNDEF (the "no array
 * here" marker, which pack and unpack must spell identically or the rest
 * of the message is misread), PMIX_DATA_BUFFER, whose unpacked form
 * must be readable and not merely present, and an info flagged
 * PMIX_INFO_PERSISTENT, whose unpacked value belongs to the receiver.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/hwloc/pmix_hwloc.h"
#include "src/mca/bfrops/base/base.h"
#include "src/mca/bfrops/base/bfrop_base_tma.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

/* Every data type the newest bfrops component registers. Keep this in
 * step with src/mca/bfrops/v70/bfrop_pmix70.c: a type that appears there
 * and not here simply goes untested. */
static pmix_data_type_t all_types[] = {
    PMIX_BOOL, PMIX_BYTE, PMIX_STRING, PMIX_SIZE, PMIX_PID, PMIX_INT,
    PMIX_INT8, PMIX_INT16, PMIX_INT32, PMIX_INT64, PMIX_UINT, PMIX_UINT8,
    PMIX_UINT16, PMIX_UINT32, PMIX_UINT64, PMIX_FLOAT, PMIX_DOUBLE,
    PMIX_TIMEVAL, PMIX_TIME, PMIX_STATUS, PMIX_VALUE, PMIX_PROC, PMIX_APP,
    PMIX_INFO, PMIX_PDATA, PMIX_BUFFER, PMIX_BYTE_OBJECT, PMIX_KVAL,
    PMIX_PERSIST, PMIX_POINTER, PMIX_SCOPE, PMIX_DATA_RANGE, PMIX_COMMAND,
    PMIX_INFO_DIRECTIVES, PMIX_DATA_TYPE, PMIX_PROC_STATE, PMIX_PROC_INFO,
    PMIX_DATA_ARRAY, PMIX_PROC_RANK, PMIX_QUERY, PMIX_COMPRESSED_STRING,
    PMIX_ALLOC_DIRECTIVE, PMIX_IOF_CHANNEL, PMIX_ENVAR, PMIX_COORD,
    PMIX_REGATTR, PMIX_JOB_STATE, PMIX_LINK_STATE, PMIX_PROC_CPUSET,
    PMIX_GEOMETRY, PMIX_DEVTYPE, PMIX_DEVICE_DIST, PMIX_ENDPOINT,
    PMIX_TOPO, PMIX_DEVICE, PMIX_RESOURCE_UNIT, PMIX_LOCTYPE,
    PMIX_PROC_NSPACE, PMIX_COMPRESSED_BYTE_OBJECT, PMIX_DATA_BUFFER,
    PMIX_ALLOC_INHERIT, PMIX_STOR_MEDIUM, PMIX_STOR_ACCESS,
    PMIX_STOR_PERSIST, PMIX_STOR_ACCESS_TYPE, PMIX_RESBLOCK_DIRECTIVE,
    PMIX_NODE_PID, PMIX_REGEX2
};

/* PMIX_REGEX is the one registered type this sweep deliberately skips.
 * The tree does not agree on the width of an element of such an array -
 * the packer strides char*, the destructor strides pmix_byte_object_t -
 * so it is intentionally not constructible. See the note in
 * pmix_bfrops_base_tma_data_array_construct(). */

#define NELEMENTS 3

/* ------------------------------------------------------------------ */
/* the two size tables behind the unpack budget                        */
/* ------------------------------------------------------------------ */

/* The unpack budget charges every array its in-memory size, and is a
 * multiple of the bytes it unpacks from. Three things have to hold for
 * that to refuse nothing well-formed, and each is a table someone has
 * to remember to update:
 *
 *  - pmix_bfrop_elem_size() names a size exactly for the types
 *    data_array_construct() can allocate, so nothing that is allocated
 *    goes uncharged;
 *  - no type's in-memory size is more than the default expansion times
 *    its smallest packed size, or a dense array of it would be refused;
 *  - that smallest packed size really is a lower bound: an empty element
 *    must pack to at least that many bytes. A minimum set too high
 *    refuses valid messages twice over - once in the count check, and
 *    once more by letting the ratio above look smaller than it is. */
static void test_size_tables_every_type(void)
{
    pmix_bfrops_module_t *mod = pmix_globals.mypeer->nptr->compat.bfrops;
    pmix_data_array_t da;
    pmix_buffer_t buf;
    pmix_status_t rc;
    size_t i, esize, minsize, packed;
    int ok_alloc = 1, ok_ratio = 1, ok_min = 1;

    for (i = 0; i < sizeof(all_types) / sizeof(all_types[0]); i++) {
        pmix_data_type_t t = all_types[i];

        esize = pmix_bfrop_elem_size(t);
        minsize = pmix_bfrop_min_packed_size(t);
        PMIX_DATA_ARRAY_CONSTRUCT(&da, 1, t);

        if ((NULL != da.array) != (0 < esize)) {
            fprintf(stdout, "    %s: construct %s an array, size table says %lu\n",
                    PMIx_Data_type_string(t), (NULL != da.array) ? "allocates" : "refuses",
                    (unsigned long) esize);
            ok_alloc = 0;
        }
        if (0 < minsize && esize > minsize * PMIX_BFROP_DEFAULT_MAX_UNPACK_EXPANSION) {
            fprintf(stdout, "    %s: %lu bytes held for %lu packed exceeds x%d\n",
                    PMIx_Data_type_string(t), (unsigned long) esize,
                    (unsigned long) minsize, PMIX_BFROP_DEFAULT_MAX_UNPACK_EXPANSION);
            ok_ratio = 0;
        }
        if (NULL != da.array && 0 < minsize) {
            PMIX_CONSTRUCT(&buf, pmix_buffer_t);
            buf.type = PMIX_BFROP_BUFFER_NON_DESC;
            rc = mod->pack(&buf, da.array, 1, t);
            if (PMIX_SUCCESS == rc) {
                /* less the one-byte count the pack writes first */
                packed = buf.bytes_used - 1;
                if (packed < minsize) {
                    fprintf(stdout, "    %s: an empty element packs to %lu bytes, table says %lu\n",
                            PMIx_Data_type_string(t), (unsigned long) packed,
                            (unsigned long) minsize);
                    ok_min = 0;
                }
            }
            PMIX_DESTRUCT(&buf);
        }
        PMIX_DATA_ARRAY_DESTRUCT(&da);
    }
    report("the element size table matches what construct allocates", ok_alloc);
    report("no element type expands past the default unpack budget", ok_ratio);
    report("every minimum packed size is a lower bound", ok_min);
}

/* ------------------------------------------------------------------ */
/* every registered type must be usable as a data-array element        */
/* ------------------------------------------------------------------ */

static void test_construct_every_type(void)
{
    size_t i;
    int ok = 1;

    for (i = 0; i < sizeof(all_types) / sizeof(all_types[0]); i++) {
        pmix_data_array_t *da = PMIx_Data_array_create(NELEMENTS, all_types[i]);

        if (NULL == da || NULL == da->array || NELEMENTS != da->size
            || all_types[i] != da->type) {
            fprintf(stdout, "    %s: construct produced no array\n",
                    PMIx_Data_type_string(all_types[i]));
            ok = 0;
        }
        if (NULL != da) {
            PMIx_Data_array_free(da);
        }
    }
    report("every registered type can back a data array", ok);
}

static void test_pack_unpack_every_type(void)
{
    size_t i;
    int ok = 1;

    for (i = 0; i < sizeof(all_types) / sizeof(all_types[0]); i++) {
        pmix_data_array_t *da;
        pmix_data_array_t out;
        pmix_data_buffer_t buf;
        pmix_status_t rc;
        int32_t cnt;

        da = PMIx_Data_array_create(NELEMENTS, all_types[i]);
        if (NULL == da) {
            continue; /* reported by test_construct_every_type */
        }
        PMIX_DATA_BUFFER_CONSTRUCT(&buf);
        rc = PMIx_Data_pack(NULL, &buf, da, 1, PMIX_DATA_ARRAY);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    %s: pack failed: %s\n",
                    PMIx_Data_type_string(all_types[i]), PMIx_Error_string(rc));
            ok = 0;
        } else {
            memset(&out, 0, sizeof(out));
            cnt = 1;
            rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
            if (PMIX_SUCCESS != rc) {
                fprintf(stdout, "    %s: unpack failed: %s\n",
                        PMIx_Data_type_string(all_types[i]), PMIx_Error_string(rc));
                ok = 0;
            } else if (out.type != all_types[i] ||
                       (PMIX_POINTER == all_types[i] ? 0 : NELEMENTS) != out.size) {
                fprintf(stdout, "    %s: unpacked as type %d size %lu\n",
                        PMIx_Data_type_string(all_types[i]), (int) out.type,
                        (unsigned long) out.size);
                ok = 0;
            }
            /* what the unpack built is ours to release */
            PMIX_DATA_ARRAY_DESTRUCT(&out);
        }
        PMIX_DATA_BUFFER_DESTRUCT(&buf);
        PMIx_Data_array_free(da);
    }
    report("every registered type round-trips as a data array", ok);
}

static void test_copy_every_type(void)
{
    size_t i;
    int ok = 1;

    for (i = 0; i < sizeof(all_types) / sizeof(all_types[0]); i++) {
        pmix_value_t src, dst;
        pmix_data_array_t *da;
        pmix_status_t rc;

        /* an unpopulated cpuset or topology names no source, which makes
         * it hwloc's: an unbound cpuset and an empty topology, both of
         * which copy */
        da = PMIx_Data_array_create(NELEMENTS, all_types[i]);
        if (NULL == da) {
            continue;
        }
        memset(&src, 0, sizeof(src));
        memset(&dst, 0, sizeof(dst));
        src.type = PMIX_DATA_ARRAY;
        src.data.darray = da;

        rc = PMIx_Value_xfer(&dst, &src);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    %s: value xfer failed: %s\n",
                    PMIx_Data_type_string(all_types[i]), PMIx_Error_string(rc));
            ok = 0;
        } else if (NULL == dst.data.darray || NELEMENTS != dst.data.darray->size
                   || all_types[i] != dst.data.darray->type) {
            fprintf(stdout, "    %s: value xfer produced a short array\n",
                    PMIx_Data_type_string(all_types[i]));
            ok = 0;
        } else {
            PMIX_VALUE_DESTRUCT(&dst);
        }
        PMIx_Data_array_free(da);
    }
    report("every registered type copies as a data array", ok);
}

/* The same question for a single value rather than an array: every
 * type a pmix_value_t can carry must be transferable and releasable as
 * a scalar too. That is answered by two more switches -
 * value_xfer() and value_destruct() in bfrop_base_tma.h - which are not
 * the ones the array sweeps above exercise, and PMIX_NODE_PID was once
 * missing from both: an xfer failed with "UNSUPPORTED TYPE" and a
 * destruct leaked the struct and its hostname.
 *
 * Each value is loaded from element 0 of a constructed array, so the
 * loader, the transfer and the comparison all see the same object. */
static pmix_data_type_t no_scalar_form[] = {
    /* no member of the value union holds one - they are array element
     * types only (see the fifth cluster in bfrops/base/AGENTS.md) */
    PMIX_VALUE, PMIX_INFO, PMIX_PDATA, PMIX_APP, PMIX_KVAL, PMIX_BUFFER,
    /* a pmix_cmd_t is the library's own wire command, not a public
     * type, so the union has no member for it. A query value is
     * packable, but only as the payload of a query request */
    PMIX_COMMAND, PMIX_QUERY,
    /* a scalar data array is test_copy_every_type's subject */
    PMIX_DATA_ARRAY,
    /* a pointer is handed over, not copied */
    PMIX_POINTER
};

static int has_scalar_form(pmix_data_type_t t)
{
    size_t n;

    for (n = 0; n < sizeof(no_scalar_form) / sizeof(no_scalar_form[0]); n++) {
        if (t == no_scalar_form[n]) {
            return 0;
        }
    }
    return 1;
}

static void test_scalar_xfer_every_type(void)
{
    size_t i;
    int ok = 1;

    for (i = 0; i < sizeof(all_types) / sizeof(all_types[0]); i++) {
        pmix_value_t src, dst;
        pmix_data_array_t *da;
        pmix_status_t rc;

        if (!has_scalar_form(all_types[i])) {
            continue;
        }
        da = PMIx_Data_array_create(1, all_types[i]);
        if (NULL == da) {
            fprintf(stdout, "    %s: could not construct an element\n",
                    PMIx_Data_type_string(all_types[i]));
            ok = 0;
            continue;
        }
        PMIX_VALUE_CONSTRUCT(&src);
        PMIX_VALUE_CONSTRUCT(&dst);
        rc = PMIx_Value_load(&src, da->array, all_types[i]);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    %s: value load failed: %s\n",
                    PMIx_Data_type_string(all_types[i]), PMIx_Error_string(rc));
            ok = 0;
        } else if (PMIX_SUCCESS != (rc = PMIx_Value_xfer(&dst, &src))) {
            fprintf(stdout, "    %s: value xfer failed: %s\n",
                    PMIx_Data_type_string(all_types[i]), PMIx_Error_string(rc));
            ok = 0;
        } else if (all_types[i] != dst.type) {
            fprintf(stdout, "    %s: value xfer changed the type to %s\n",
                    PMIx_Data_type_string(all_types[i]),
                    PMIx_Data_type_string(dst.type));
            ok = 0;
        } else {
            /* and it prints - as a value, and as an element of an array.
             * Every printer answers a status, and one that answered
             * pmix_asprintf's length instead failed every caller */
            char *txt = PMIx_Value_string(&dst);
            pmix_value_t arr;
            /* "printed" means rendered: the printers' fallback for a
             * type they have no case for also answers a string */
            if (NULL == txt || NULL != strstr(txt, "UNPRINTABLE")) {
                fprintf(stdout, "    %s: value does not print\n",
                        PMIx_Data_type_string(all_types[i]));
                ok = 0;
            }
            free(txt);
            PMIX_VALUE_CONSTRUCT(&arr);
            arr.type = PMIX_DATA_ARRAY;
            arr.data.darray = da;
            txt = PMIx_Value_string(&arr);
            if (NULL == txt || NULL != strstr(txt, "UNPRINTABLE")) {
                fprintf(stdout, "    %s: array does not print\n",
                        PMIx_Data_type_string(all_types[i]));
                ok = 0;
            }
            free(txt);
            /* and it packs and unpacks as a value. pack_val() and
             * unpack_val() have their own switch, and PMIX_DATA_BUFFER
             * was packed from the union itself where unpack reads a
             * pointer to it. (A PMIX_COMPRESSED_STRING is expanded into
             * a PMIX_STRING on the way in - see bfrops/base/AGENTS.md -
             * and an empty element is not compressed data at all.) */
            if (PMIX_COMPRESSED_STRING != all_types[i]) {
                pmix_data_buffer_t buf;
                pmix_value_t back;
                int32_t cnt = 1;

                PMIX_DATA_BUFFER_CONSTRUCT(&buf);
                PMIX_VALUE_CONSTRUCT(&back);
                rc = PMIx_Data_pack(NULL, &buf, &dst, 1, PMIX_VALUE);
                if (PMIX_SUCCESS == rc) {
                    rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_VALUE);
                }
                if (PMIX_SUCCESS != rc || all_types[i] != back.type ||
                    PMIX_EQUAL != PMIx_Value_compare(&dst, &back)) {
                    fprintf(stdout, "    %s: value does not pack and unpack (%s)\n",
                            PMIx_Data_type_string(all_types[i]), PMIx_Error_string(rc));
                    ok = 0;
                }
                PMIX_VALUE_DESTRUCT(&back);
                PMIX_DATA_BUFFER_DESTRUCT(&buf);
            }
        }
        PMIX_VALUE_DESTRUCT(&dst);
        PMIX_VALUE_DESTRUCT(&src);
        PMIx_Data_array_free(da);
    }
    report("every type with a scalar form transfers, prints and packs as a value", ok);
}

/* A node/pid value carries an allocated hostname, so a destruct that
 * does not know the type leaks it (visible under LeakSanitizer), and a
 * transfer that does not know it fails outright. */
static void test_node_pid_value_xfer(void)
{
    pmix_node_pid_t np;
    pmix_value_t src, dst;
    pmix_status_t rc;
    int ok;

    memset(&np, 0, sizeof(np));
    np.hostname = "node-a";
    np.nodeid = 7;
    np.pid = 4242;
    PMIX_VALUE_CONSTRUCT(&src);
    PMIX_VALUE_CONSTRUCT(&dst);
    rc = PMIx_Value_load(&src, &np, PMIX_NODE_PID);
    ok = (PMIX_SUCCESS == rc);
    if (ok) {
        rc = PMIx_Value_xfer(&dst, &src);
        ok = (PMIX_SUCCESS == rc) && (PMIX_NODE_PID == dst.type) &&
             (NULL != dst.data.nodepid) && (NULL != dst.data.nodepid->hostname) &&
             (0 == strcmp("node-a", dst.data.nodepid->hostname)) &&
             (dst.data.nodepid->hostname != src.data.nodepid->hostname) &&
             (7 == dst.data.nodepid->nodeid) && (4242 == dst.data.nodepid->pid);
    }
    PMIX_VALUE_DESTRUCT(&dst);
    PMIX_VALUE_DESTRUCT(&src);
    ok = ok && (PMIX_UNDEF == src.type) && (NULL == src.data.nodepid);
    report("a node/pid value transfers and destructs", ok);
}

/* The sweep above loads empty elements, so it cannot see a defect that
 * shows only in a non-zero field. A registered attribute's type is one:
 * it is packed unsigned, and was unpacked signed, which the size-based
 * integer encoding writes differently - 3 came back as 65534. Zero
 * survives that, so the sweep passed. */
static void test_regattr_type_survives_pack(void)
{
    pmix_regattr_t ra, *ras;
    pmix_data_array_t *da;
    pmix_value_t v, back;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t cnt;
    int ok = 1;
    size_t n;
    char *desc[] = {"a description", NULL};

    memset(&ra, 0, sizeof(ra));
    ra.name = "PMIX_EXAMPLE";
    PMIx_Load_key(ra.string, "pmix.example");
    ra.type = PMIX_UINT32;
    ra.description = desc;

    /* as a value */
    PMIX_VALUE_CONSTRUCT(&v);
    PMIX_VALUE_CONSTRUCT(&back);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Value_load(&v, &ra, PMIX_REGATTR);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_pack(NULL, &buf, &v, 1, PMIX_VALUE);
    }
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_VALUE);
    }
    if (PMIX_SUCCESS != rc || PMIX_REGATTR != back.type || NULL == back.data.ptr ||
        PMIX_UINT32 != ((pmix_regattr_t *) back.data.ptr)->type) {
        fprintf(stdout, "    regattr value: type did not survive (%s)\n",
                PMIx_Error_string(rc));
        ok = 0;
    }
    PMIX_VALUE_DESTRUCT(&back);
    PMIX_VALUE_DESTRUCT(&v);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* and as the elements of an array, which is how a query answers */
    da = PMIx_Data_array_create(3, PMIX_REGATTR);
    ras = (pmix_regattr_t *) da->array;
    for (n = 0; n < 3; n++) {
        ras[n].name = strdup("PMIX_EXAMPLE");
        PMIx_Load_key(ras[n].string, "pmix.example");
        ras[n].type = (pmix_data_type_t) (PMIX_BOOL + n * 10);
    }
    PMIX_VALUE_CONSTRUCT(&v);
    PMIX_VALUE_CONSTRUCT(&back);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    v.type = PMIX_DATA_ARRAY;
    v.data.darray = da;
    rc = PMIx_Data_pack(NULL, &buf, &v, 1, PMIX_VALUE);
    cnt = 1;
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_VALUE);
    }
    if (PMIX_SUCCESS != rc || PMIX_DATA_ARRAY != back.type || NULL == back.data.darray ||
        3 != back.data.darray->size) {
        fprintf(stdout, "    regattr array: did not survive (%s)\n", PMIx_Error_string(rc));
        ok = 0;
    } else {
        ras = (pmix_regattr_t *) back.data.darray->array;
        for (n = 0; n < 3; n++) {
            if ((pmix_data_type_t) (PMIX_BOOL + n * 10) != ras[n].type) {
                fprintf(stdout, "    regattr array: element %d type %u came back as %u\n",
                        (int) n, (unsigned) (PMIX_BOOL + n * 10), (unsigned) ras[n].type);
                ok = 0;
            }
        }
    }
    PMIX_VALUE_DESTRUCT(&back);
    PMIX_VALUE_DESTRUCT(&v);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    report("a registered attribute's type survives pack and unpack", ok);
}

/* A cpuset in the library's flat form whose list does not parse cannot
 * be copied - the interesting part is that declining leaves the heap
 * intact rather than releasing the element block twice. */
static void test_uncopyable_cpuset_array_declines_cleanly(void)
{
    pmix_value_t src, dst;
    pmix_data_array_t *da;
    pmix_cpuset_t *cs;
    pmix_status_t rc;
    int ok;

    da = PMIx_Data_array_create(NELEMENTS, PMIX_PROC_CPUSET);
    if (NULL == da) {
        report("an uncopyable cpuset array declines without a double free", 0);
        return;
    }
    cs = (pmix_cpuset_t *) da->array;
    cs[NELEMENTS - 1].source = strdup(PMIX_HWLOC_FLAT_SOURCE);
    cs[NELEMENTS - 1].bitmap = strdup("not a list");
    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));
    src.type = PMIX_DATA_ARRAY;
    src.data.darray = da;

    rc = PMIx_Value_xfer(&dst, &src);
    ok = (PMIX_SUCCESS != rc && NULL == dst.data.darray);

    /* if the block had been released twice the process would be gone by
     * now; make sure the source is still intact and still freeable */
    ok = ok && (NULL != da->array) && (NELEMENTS == da->size);
    /* the flat form is the allocator's to release, so the free leaves it */
    free(cs[NELEMENTS - 1].source);
    free(cs[NELEMENTS - 1].bitmap);
    cs[NELEMENTS - 1].source = NULL;
    cs[NELEMENTS - 1].bitmap = NULL;
    PMIx_Data_array_free(da);

    report("an uncopyable cpuset array declines without a double free", ok);
}

/* ------------------------------------------------------------------ */
/* an undefined element type is a marker, and must be one on both sides */
/* ------------------------------------------------------------------ */

static void test_undef_array_keeps_the_stream_in_step(void)
{
    pmix_data_buffer_t buf;
    pmix_data_array_t da, out;
    pmix_status_t rc;
    int32_t cnt;
    char *sentinel = "SENTINEL";
    char *back = NULL;
    int ok = 1;

    /* a descriptor with no element type: exactly what copying a value
     * whose darray pointer was NULL hands back */
    memset(&da, 0, sizeof(da));

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &da, 1, PMIX_DATA_ARRAY);
    ok = ok && (PMIX_SUCCESS == rc);
    rc = PMIx_Data_pack(NULL, &buf, &sentinel, 1, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    ok = ok && (PMIX_SUCCESS == rc) && (PMIX_UNDEF == out.type) && (0 == out.size);

    /* the real assertion: whatever follows the marker must still be
     * where the reader expects it */
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc) && (NULL != back)
         && (0 == strcmp(back, "SENTINEL"));
    if (NULL != back) {
        free(back);
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("an undefined-element array does not desync the stream", ok);
}

/* ------------------------------------------------------------------ */
/* each component writes an untyped array descriptor as its release did */
/* ------------------------------------------------------------------ */

/* Releases before v6.1 write an untyped descriptor as its type tag and
 * its size, and read the size back; v6.1 and later write and read the
 * tag alone. Each component speaks for a release, so each must use that
 * release's form - a peer of an earlier release otherwise misreads every
 * field after the descriptor. The expected bytes are assembled here from
 * bare values, each packed with the component's own encoders, so the
 * check does not depend on the array code it is checking. */

/* every pack of one value is [count 1][value]; the count is an int32,
 * so packing the int32 1 yields the prefix twice over */
static size_t count_prefix_len(pmix_bfrops_module_t *mod)
{
    pmix_buffer_t tmp;
    int32_t one = 1;
    size_t len = 0;

    PMIX_CONSTRUCT(&tmp, pmix_buffer_t);
    tmp.type = PMIX_BFROP_BUFFER_NON_DESC;
    if (PMIX_SUCCESS == mod->pack(&tmp, &one, 1, PMIX_INT32)) {
        len = tmp.bytes_used / 2;
    }
    PMIX_DESTRUCT(&tmp);
    return len;
}

typedef struct {
    char *bytes;
    size_t len;
} wire_t;

static int wire_add(wire_t *w, const char *bytes, size_t n)
{
    char *grown = (char *) realloc(w->bytes, w->len + n);

    if (NULL == grown) {
        return 0;
    }
    w->bytes = grown;
    memcpy(w->bytes + w->len, bytes, n);
    w->len += n;
    return 1;
}

/* append what the component packs for one value: with its count prefix
 * when "whole", or the bare value when not */
static int wire_pack(wire_t *w, pmix_bfrops_module_t *mod, const void *val,
                     pmix_data_type_t type, int whole)
{
    pmix_buffer_t tmp;
    size_t skip = whole ? 0 : count_prefix_len(mod);
    int ok;

    PMIX_CONSTRUCT(&tmp, pmix_buffer_t);
    tmp.type = PMIX_BFROP_BUFFER_NON_DESC;
    ok = (PMIX_SUCCESS == mod->pack(&tmp, val, 1, type)) && (0 < skip || whole)
         && (tmp.bytes_used > skip)
         && wire_add(w, tmp.base_ptr + skip, tmp.bytes_used - skip);
    PMIX_DESTRUCT(&tmp);
    return ok;
}

/* hand the assembled bytes to a buffer the component can unpack */
static void wire_load(pmix_buffer_t *buf, wire_t *w)
{
    PMIX_CONSTRUCT(buf, pmix_buffer_t);
    buf->type = PMIX_BFROP_BUFFER_NON_DESC;
    buf->base_ptr = w->bytes;
    buf->bytes_allocated = w->len;
    buf->bytes_used = w->len;
    buf->unpack_ptr = buf->base_ptr;
    buf->pack_ptr = buf->base_ptr + w->len;
    w->bytes = NULL;
    w->len = 0;
}

static void check_untyped_descriptor_layout(const char *version, int sized)
{
    pmix_bfrops_module_t *mod;
    pmix_buffer_t buf;
    pmix_data_array_t da, out;
    pmix_value_t val, vout;
    uint16_t undef = PMIX_UNDEF;
    size_t zero = 0, five = 5;
    char *sentinel = "SENTINEL";
    char *back = NULL;
    wire_t want = {NULL, 0}, got = {NULL, 0};
    char label[128];
    pmix_status_t rc;
    int32_t cnt;
    int ok;

    mod = pmix_bfrops_base_assign_module(version);
    if (NULL == mod) {
        fprintf(stdout, "  SKIP: bfrops %s not available\n", version);
        return;
    }

    /* the bytes of an untyped descriptor: [count 1][PMIX_UNDEF], and
     * then [size 0] where the release wrote one */
    memset(&da, 0, sizeof(da));
    ok = wire_pack(&got, mod, &da, PMIX_DATA_ARRAY, 1);
    ok = ok && wire_pack(&want, mod, &undef, PMIX_UINT16, 1);
    if (sized) {
        ok = ok && wire_pack(&want, mod, &zero, PMIX_SIZE, 0);
    }
    ok = ok && (want.len == got.len) && (0 == memcmp(want.bytes, got.bytes, want.len));
    free(want.bytes);
    free(got.bytes);
    want.bytes = got.bytes = NULL;
    want.len = got.len = 0;
    snprintf(label, sizeof(label), "%s: an untyped descriptor is written %s", version,
             sized ? "as tag and size" : "as the tag alone");
    report(label, ok);

    /* a value whose array pointer is NULL round-trips and keeps the
     * stream in step */
    PMIX_VALUE_CONSTRUCT(&val);
    val.type = PMIX_DATA_ARRAY;
    val.data.darray = NULL;
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.type = PMIX_BFROP_BUFFER_NON_DESC;
    rc = mod->pack(&buf, &val, 1, PMIX_VALUE);
    ok = (PMIX_SUCCESS == rc);
    rc = mod->pack(&buf, &sentinel, 1, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc);
    PMIX_VALUE_CONSTRUCT(&vout);
    cnt = 1;
    rc = mod->unpack(&buf, &vout, &cnt, PMIX_VALUE);
    ok = ok && (PMIX_SUCCESS == rc) && (PMIX_DATA_ARRAY == vout.type);
    cnt = 1;
    rc = mod->unpack(&buf, &back, &cnt, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc) && (NULL != back) && (0 == strcmp(back, sentinel));
    free(back);
    back = NULL;
    PMIX_VALUE_DESTRUCT(&vout);
    PMIX_DESTRUCT(&buf);
    snprintf(label, sizeof(label), "%s: a NULL array value keeps the stream in step", version);
    report(label, ok);

    if (!sized) {
        return;
    }

    /* what a peer of an earlier release sends for an untyped descriptor
     * that still holds a size: [count 1][PMIX_UNDEF][5], no elements */
    ok = wire_pack(&want, mod, &undef, PMIX_UINT16, 1);
    ok = ok && wire_pack(&want, mod, &five, PMIX_SIZE, 0);
    ok = ok && wire_pack(&want, mod, &sentinel, PMIX_STRING, 1);
    if (!ok) {
        free(want.bytes);
        report("could not assemble an earlier release's descriptor", 0);
        return;
    }
    wire_load(&buf, &want);
    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = mod->unpack(&buf, &out, &cnt, PMIX_DATA_ARRAY);
    ok = (PMIX_SUCCESS == rc) && (PMIX_UNDEF == out.type) && (0 == out.size)
         && (NULL == out.array);
    cnt = 1;
    rc = mod->unpack(&buf, &back, &cnt, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc) && (NULL != back) && (0 == strcmp(back, sentinel));
    free(back);
    PMIX_DESTRUCT(&buf);
    snprintf(label, sizeof(label), "%s: an earlier release's untyped descriptor is read", version);
    report(label, ok);
}

static void test_untyped_descriptor_per_release(void)
{
#if PMIX_ENABLE_LEGACY_SUPPORT
    check_untyped_descriptor_layout("v21", 1);
    check_untyped_descriptor_layout("v3", 1);
    check_untyped_descriptor_layout("v4", 1);
    check_untyped_descriptor_layout("v41", 1);
    check_untyped_descriptor_layout("v51", 1);
    check_untyped_descriptor_layout("v61", 0);
#endif
    check_untyped_descriptor_layout("v70", 0);
}

static void test_null_darray_value_keeps_the_stream_in_step(void)
{
    pmix_data_buffer_t buf;
    pmix_value_t v, out;
    pmix_status_t rc;
    int32_t cnt;
    char *sentinel = "AFTER";
    char *back = NULL;
    int ok = 1;

    /* a value that says "data array" and carries no array */
    memset(&v, 0, sizeof(v));
    v.type = PMIX_DATA_ARRAY;
    v.data.darray = NULL;

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &v, 1, PMIX_VALUE);
    ok = ok && (PMIX_SUCCESS == rc);
    rc = PMIx_Data_pack(NULL, &buf, &sentinel, 1, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_VALUE);
    ok = ok && (PMIX_SUCCESS == rc);

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc) && (NULL != back)
         && (0 == strcmp(back, "AFTER"));
    if (NULL != back) {
        free(back);
    }
    PMIX_VALUE_DESTRUCT(&out);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    report("a NULL-array value does not desync the stream", ok);
}

/* ------------------------------------------------------------------ */
/* a nested data buffer must come back readable                        */
/* ------------------------------------------------------------------ */

static void test_data_buffer_roundtrip_is_readable(void)
{
    pmix_data_buffer_t outer, inner, got;
    pmix_status_t rc;
    int32_t cnt;
    char *payload = "nested";
    char *back = NULL;
    int ok = 1;

    PMIX_DATA_BUFFER_CONSTRUCT(&inner);
    rc = PMIx_Data_pack(NULL, &inner, &payload, 1, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc);

    PMIX_DATA_BUFFER_CONSTRUCT(&outer);
    rc = PMIx_Data_pack(NULL, &outer, &inner, 1, PMIX_DATA_BUFFER);
    ok = ok && (PMIX_SUCCESS == rc);

    PMIX_DATA_BUFFER_CONSTRUCT(&got);
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &outer, &got, &cnt, PMIX_DATA_BUFFER);
    ok = ok && (PMIX_SUCCESS == rc);

    /* recovering the payload is only half the job - without the cursors
     * and the allocation size the caller cannot read a single value out
     * of what it was handed */
    ok = ok && (got.bytes_used == inner.bytes_used)
         && (got.bytes_allocated >= got.bytes_used)
         && (NULL != got.unpack_ptr) && (NULL != got.pack_ptr);

    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &got, &back, &cnt, PMIX_STRING);
    ok = ok && (PMIX_SUCCESS == rc) && (NULL != back)
         && (0 == strcmp(back, "nested"));
    if (NULL != back) {
        free(back);
    }

    PMIX_DATA_BUFFER_DESTRUCT(&got);
    PMIX_DATA_BUFFER_DESTRUCT(&outer);
    PMIX_DATA_BUFFER_DESTRUCT(&inner);

    report("an unpacked data buffer can be read from", ok);
}

/* PMIX_INFO_PERSISTENT says an info's value belongs to someone else, so
 * a destruct leaves it alone. The flag travels with the info, but the
 * value an unpack produces is allocated by the unpack: the receiver owns
 * it, and an info that kept the sender's flag would never free it. The
 * unpacked info must therefore come back without that one flag, and
 * with every other flag it was sent with. */
static void test_unpacked_info_is_not_persistent(void)
{
    pmix_data_buffer_t buf;
    pmix_info_t sent, got;
    pmix_status_t rc;
    int32_t cnt;
    int ok = 1;

    PMIX_INFO_LOAD(&sent, "test.key", "value", PMIX_STRING);
    PMIx_Info_required(&sent);
    PMIx_Info_persistent(&sent);

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &sent, 1, PMIX_INFO);
    ok = ok && (PMIX_SUCCESS == rc);

    PMIX_INFO_CONSTRUCT(&got);
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &got, &cnt, PMIX_INFO);
    ok = ok && (PMIX_SUCCESS == rc);
    if (ok && PMIx_Info_is_persistent(&got)) {
        fprintf(stdout, "    the unpacked info kept PMIX_INFO_PERSISTENT\n");
        ok = 0;
    }
    if (ok && !PMIx_Info_is_required(&got)) {
        fprintf(stdout, "    the unpacked info lost PMIX_INFO_REQD\n");
        ok = 0;
    }
    ok = ok && (PMIX_STRING == got.value.type) && (NULL != got.value.data.string)
         && (0 == strcmp(got.value.data.string, "value"));

    PMIX_INFO_DESTRUCT(&got);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    /* the sender's copy is flagged persistent, so its destruct would leave
     * the string behind */
    free(sent.value.data.string);

    report("an unpacked info owns its value", ok);
}

/* ------------------------------------------------------------------ */
/* a kval array with unfilled elements must pack rather than crash      */
/* ------------------------------------------------------------------ */

static void test_kval_array_with_empty_elements(void)
{
    pmix_data_array_t *da;
    pmix_data_array_t out;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t cnt;
    int ok = 1;

    da = PMIx_Data_array_create(NELEMENTS, PMIX_KVAL);
    if (NULL == da || NULL == da->array) {
        report("a kval array with empty elements packs", 0);
        return;
    }
    /* every element still has a NULL key and a NULL value pointer */
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, da, 1, PMIX_DATA_ARRAY);
    ok = ok && (PMIX_SUCCESS == rc);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    ok = ok && (PMIX_SUCCESS == rc) && (NELEMENTS == out.size);
    if (PMIX_SUCCESS == rc) {
        PMIX_DATA_ARRAY_DESTRUCT(&out);
    }

    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIx_Data_array_free(da);

    report("a kval array with empty elements packs", ok);
}

/* ------------------------------------------------------------------ */
/* a populated array must survive the round trip with its contents      */
/* ------------------------------------------------------------------ */

static void test_populated_array_contents_survive(void)
{
    pmix_data_array_t da;
    pmix_data_array_t out;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t cnt;
    int32_t *vals;
    int ok = 1;
    size_t n;

    PMIX_DATA_ARRAY_CONSTRUCT(&da, 5, PMIX_INT32);
    vals = (int32_t *) da.array;
    for (n = 0; n < 5; n++) {
        vals[n] = (int32_t) (n * 1000) - 2000;
    }

    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &da, 1, PMIX_DATA_ARRAY);
    ok = ok && (PMIX_SUCCESS == rc);

    memset(&out, 0, sizeof(out));
    cnt = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &out, &cnt, PMIX_DATA_ARRAY);
    ok = ok && (PMIX_SUCCESS == rc) && (5 == out.size) && (PMIX_INT32 == out.type);
    if (ok) {
        int32_t *got = (int32_t *) out.array;
        for (n = 0; n < 5; n++) {
            if (got[n] != vals[n]) {
                ok = 0;
                break;
            }
        }
    }
    PMIX_DATA_ARRAY_DESTRUCT(&out);
    PMIX_DATA_BUFFER_DESTRUCT(&buf);
    PMIX_DATA_ARRAY_DESTRUCT(&da);

    report("a populated int32 array round-trips its contents", ok);
}

/* PMIX_INFO_DIRECTIVES, PMIX_DATA_TYPE and PMIX_IOF_CHANNEL were
 * registered types - packable, unpackable, copyable as array elements -
 * with no member of the value union, so a value of one of them crossed
 * the wire intact and then could not be loaded, transferred (hence not
 * stored), unloaded, compared or printed, and PMIx_Value_get_size()
 * left its payload out. The sweep above loads empty elements, so this
 * one uses non-zero contents and checks they survive each step. */
static int check_named_value(pmix_data_type_t t, const void *a, const void *b,
                             size_t width, const char *aname, uint32_t anum)
{
    pmix_value_t va, vb, dst, back, arr, arr2;
    pmix_data_array_t *da, *db;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    uint64_t store = 0;
    void *out = &store;
    size_t sz = 0;
    uint32_t num = 0;
    int32_t cnt = 1;
    char *txt;
    int ok = 1;
    const char *tn = PMIx_Data_type_string(t);

#define NV_FAIL(what)                                          \
    do {                                                       \
        fprintf(stdout, "    %s: %s\n", tn, what);             \
        ok = 0;                                                \
    } while (0)

    PMIX_VALUE_CONSTRUCT(&va);
    PMIX_VALUE_CONSTRUCT(&vb);
    PMIX_VALUE_CONSTRUCT(&dst);
    PMIX_VALUE_CONSTRUCT(&back);
    if (PMIX_SUCCESS != PMIx_Value_load(&va, a, t) ||
        PMIX_SUCCESS != PMIx_Value_load(&vb, b, t)) {
        NV_FAIL("value load failed");
        goto done;
    }
    if (0 != memcmp(&va.data, a, width)) {
        NV_FAIL("value load did not store the contents");
    }
    if (PMIX_SUCCESS != PMIx_Value_xfer(&dst, &va) || t != dst.type ||
        PMIX_EQUAL != PMIx_Value_compare(&dst, &va)) {
        NV_FAIL("value xfer did not reproduce the value");
    }
    if (PMIX_EQUAL == PMIx_Value_compare(&va, &vb)) {
        NV_FAIL("two different values compare equal");
    }
    rc = PMIx_Value_unload(&va, &out, &sz);
    if (PMIX_SUCCESS != rc || width != sz || 0 != memcmp(out, a, width)) {
        NV_FAIL("value unload did not return the contents");
    }
    if (PMIX_SUCCESS != PMIx_Value_get_size(&va, &sz) ||
        sizeof(pmix_value_t) + width != sz) {
        NV_FAIL("value size leaves out the payload");
    }
    if (PMIX_SUCCESS != PMIx_Value_get_number(&va, &num, PMIX_UINT32) || anum != num) {
        NV_FAIL("value does not read back as a number");
    }
    txt = PMIx_Value_string(&va);
    if (NULL == txt || NULL == strstr(txt, aname)) {
        NV_FAIL("value does not print its contents");
    }
    free(txt);
    PMIX_DATA_BUFFER_CONSTRUCT(&buf);
    rc = PMIx_Data_pack(NULL, &buf, &va, 1, PMIX_VALUE);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &back, &cnt, PMIX_VALUE);
    }
    if (PMIX_SUCCESS != rc || t != back.type || 0 != memcmp(&back.data, a, width)) {
        NV_FAIL("value contents do not survive pack and unpack");
    }
    PMIX_DATA_BUFFER_DESTRUCT(&buf);

    /* and as the elements of an array */
    da = PMIx_Data_array_create(2, t);
    db = PMIx_Data_array_create(2, t);
    if (NULL == da || NULL == db) {
        NV_FAIL("could not construct an array");
        PMIx_Data_array_free(da);
        PMIx_Data_array_free(db);
        goto done;
    }
    memcpy(da->array, a, width);
    memcpy((char *) da->array + width, b, width);
    memcpy(db->array, a, width);
    memcpy((char *) db->array + width, a, width);
    PMIX_VALUE_CONSTRUCT(&arr);
    PMIX_VALUE_CONSTRUCT(&arr2);
    arr.type = PMIX_DATA_ARRAY;
    arr.data.darray = da;
    arr2.type = PMIX_DATA_ARRAY;
    arr2.data.darray = db;
    if (PMIX_EQUAL != PMIx_Value_compare(&arr, &arr)) {
        NV_FAIL("array does not compare equal to itself");
    }
    if (PMIX_EQUAL == PMIx_Value_compare(&arr, &arr2)) {
        NV_FAIL("two different arrays compare equal");
    }
    if (PMIX_SUCCESS != PMIx_Value_get_size(&arr, &sz) ||
        sizeof(pmix_value_t) + sizeof(pmix_data_array_t) + 2 * width != sz) {
        NV_FAIL("array size leaves out the elements");
    }
    txt = PMIx_Value_string(&arr);
    if (NULL == txt || NULL == strstr(txt, aname) || NULL != strstr(txt, "UNPRINTABLE")) {
        NV_FAIL("array does not print its elements");
    }
    free(txt);
    PMIx_Data_array_free(da);
    PMIx_Data_array_free(db);

done:
#undef NV_FAIL
    PMIX_VALUE_DESTRUCT(&back);
    PMIX_VALUE_DESTRUCT(&dst);
    PMIX_VALUE_DESTRUCT(&vb);
    PMIX_VALUE_DESTRUCT(&va);
    return ok;
}

static void test_named_values_keep_their_contents(void)
{
    pmix_info_directives_t d1 = PMIX_INFO_REQD, d2 = PMIX_INFO_ARRAY_END;
    pmix_data_type_t t1 = PMIX_STRING, t2 = PMIX_PROC;
    pmix_iof_channel_t c1 = PMIX_FWD_STDOUT_CHANNEL, c2 = PMIX_FWD_STDERR_CHANNEL;
    int ok = 1;

    ok &= check_named_value(PMIX_INFO_DIRECTIVES, &d1, &d2, sizeof(d1),
                            "REQUIRED", (uint32_t) d1);
    ok &= check_named_value(PMIX_DATA_TYPE, &t1, &t2, sizeof(t1),
                            "PMIX_STRING", (uint32_t) t1);
    ok &= check_named_value(PMIX_IOF_CHANNEL, &c1, &c2, sizeof(c1),
                            "STDOUT", (uint32_t) c1);
    report("directive, data-type and channel values keep their contents", ok);
}

/* ------------------------------------------------------------------ */
/* two arrays are equal when every element is                           */
/* ------------------------------------------------------------------ */

static pmix_value_cmp_t cmp_arrays(pmix_data_array_t *a, pmix_data_array_t *b)
{
    pmix_value_t va = {.type = PMIX_DATA_ARRAY, .data.darray = a};
    pmix_value_t vb = {.type = PMIX_DATA_ARRAY, .data.darray = b};

    return PMIx_Value_compare(&va, &vb);
}

/* three arrays of two integers, the last integer being "last" */
static pmix_data_array_t *nested_ints(int last)
{
    pmix_data_array_t *da = PMIx_Data_array_create(3, PMIX_DATA_ARRAY);
    pmix_data_array_t *in = (pmix_data_array_t *) da->array;

    for (int n = 0; n < 3; n++) {
        PMIX_DATA_ARRAY_CONSTRUCT(&in[n], 2, PMIX_INT);
        ((int *) in[n].array)[0] = n;
        ((int *) in[n].array)[1] = (2 == n) ? last : 7;
    }
    return da;
}

static pmix_data_array_t *two_strings(const char *first, const char *second)
{
    pmix_data_array_t *da = PMIx_Data_array_create(2, PMIX_STRING);

    ((char **) da->array)[0] = (NULL == first) ? NULL : strdup(first);
    ((char **) da->array)[1] = (NULL == second) ? NULL : strdup(second);
    return da;
}

static void test_array_comparison(void)
{
    pmix_data_array_t *a, *b, *c;
    pmix_proc_t p, q;
    pmix_value_t vp = {.type = PMIX_PROC, .data.proc = &p};
    pmix_value_t vq = {.type = PMIX_PROC, .data.proc = &q};

    a = nested_ints(5);
    b = nested_ints(5);
    c = nested_ints(6);
    report("compare: equal arrays of arrays", PMIX_EQUAL == cmp_arrays(a, b));
    report("compare: arrays of arrays that differ in the last one",
           PMIX_VALUE2_GREATER == cmp_arrays(a, c) && PMIX_VALUE1_GREATER == cmp_arrays(c, a));
    PMIx_Data_array_free(a);
    PMIx_Data_array_free(b);
    PMIx_Data_array_free(c);

    a = two_strings("one", "two");
    b = two_strings("one", "two");
    c = two_strings("one", "twp");
    report("compare: equal arrays of strings", PMIX_EQUAL == cmp_arrays(a, b));
    report("compare: arrays of strings that differ in the last one",
           PMIX_VALUE2_GREATER == cmp_arrays(a, c) && PMIX_VALUE1_GREATER == cmp_arrays(c, a));
    PMIx_Data_array_free(b);
    b = two_strings("one", NULL);
    report("compare: an array of strings with one missing",
           PMIX_VALUE1_GREATER == cmp_arrays(a, b) && PMIX_EQUAL == cmp_arrays(b, b));
    PMIx_Data_array_free(a);
    PMIx_Data_array_free(b);
    PMIx_Data_array_free(c);

    /* a namespace written over older bytes */
    memset(&p, 'x', sizeof(p));
    memset(&q, 'y', sizeof(q));
    snprintf(p.nspace, sizeof(p.nspace), "job");
    snprintf(q.nspace, sizeof(q.nspace), "job");
    p.rank = 300;
    q.rank = 300;
    report("compare: what follows a namespace's terminator is not looked at",
           PMIX_EQUAL == PMIx_Value_compare(&vp, &vq));
    a = PMIx_Data_array_create(1, PMIX_PROC);
    b = PMIx_Data_array_create(1, PMIX_PROC);
    *(pmix_proc_t *) a->array = p;
    *(pmix_proc_t *) b->array = q;
    report("compare: ...nor in an array", PMIX_EQUAL == cmp_arrays(a, b));
    q.rank = 511;
    *(pmix_proc_t *) b->array = q;
    report("compare: a different rank is seen",
           PMIX_VALUE2_GREATER == PMIx_Value_compare(&vp, &vq) &&
           PMIX_VALUE2_GREATER == cmp_arrays(a, b));
    PMIx_Data_array_free(a);
    PMIx_Data_array_free(b);
}

/* ------------------------------------------------------------------ */

/* An allocator over the heap that refuses its Nth request, and counts what
 * is outstanding */
static int fa_refuse = -1;
static int fa_requests = 0;
static int fa_live = 0;

static bool fa_refused(void)
{
    return fa_requests++ == fa_refuse;
}

static void *fa_calloc(pmix_tma_t *tma, size_t n, size_t size)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    if (fa_refused()) {
        return NULL;
    }
    ++fa_live;
    return calloc(n, size);
}

static void *fa_malloc(pmix_tma_t *tma, size_t size)
{
    return fa_calloc(tma, 1, size);
}

static void *fa_realloc(pmix_tma_t *tma, void *ptr, size_t size)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    if (fa_refused()) {
        return NULL;
    }
    if (NULL == ptr) {
        ++fa_live;
    }
    return realloc(ptr, size);
}

static char *fa_strdup(pmix_tma_t *tma, const char *s)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    if (fa_refused()) {
        return NULL;
    }
    ++fa_live;
    return strdup(s);
}

static void fa_free(pmix_tma_t *tma, void *ptr)
{
    PMIX_HIDE_UNUSED_PARAMS(tma);
    if (NULL != ptr) {
        --fa_live;
        free(ptr);
    }
}

static pmix_tma_t fa_tma = {
    .tma_malloc = fa_malloc,
    .tma_calloc = fa_calloc,
    .tma_realloc = fa_realloc,
    .tma_strdup = fa_strdup,
    .tma_free = fa_free,
    .data_context = NULL,
    .data_ptr = NULL
};

/* Copy an array of elements that hold lists of strings, refusing each
 * request of the copy in turn. A copy that is short a list has to say so,
 * and give back what it had taken; the one that is refused nothing has to
 * hold them all. */
static void test_string_lists_report_a_failed_copy(void)
{
    static char *strs[] = {"one", "two", "three", NULL};
    static char *none[] = {NULL};
    static const pmix_data_type_t types[] = {PMIX_APP, PMIX_QUERY, PMIX_REGATTR};
    pmix_data_array_t src, *dst;
    pmix_regattr_t ra[2], *rcopy;
    pmix_app_t apps[2];
    pmix_query_t qs[2];
    char **list = NULL, **empty = NULL;
    pmix_status_t rc;
    size_t t;
    int n;
    bool ok;

    memset(apps, 0, sizeof(apps));
    memset(qs, 0, sizeof(qs));
    memset(ra, 0, sizeof(ra));
    apps[0].argv = strs;
    apps[0].env = none;
    apps[1].argv = strs;
    apps[1].env = strs;
    qs[0].keys = strs;
    qs[1].keys = strs;
    ra[0].description = strs;
    ra[1].description = strs;

    for (t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
        src.type = types[t];
        src.size = 2;
        src.array = (PMIX_APP == types[t]) ? (void *) apps
                    : (PMIX_QUERY == types[t]) ? (void *) qs : (void *) ra;
        ok = true;
        for (n = 0; n < 200; n++) {
            fa_refuse = n;
            fa_requests = 0;
            fa_live = 0;
            dst = NULL;
            rc = pmix_bfrops_base_tma_copy_darray(&dst, &src, PMIX_DATA_ARRAY, &fa_tma);
            if (fa_requests <= n) {
                /* nothing was refused */
                break;
            }
            if (PMIX_SUCCESS == rc || 0 != fa_live) {
                fprintf(stdout, "    %s, request %d refused: %s, %d outstanding\n",
                        PMIx_Data_type_string(types[t]), n, PMIx_Error_string(rc), fa_live);
                ok = false;
            }
        }
        list = NULL;
        empty = none;
        if (PMIX_SUCCESS == rc && NULL != dst && 2 == dst->size) {
            if (PMIX_APP == types[t]) {
                list = ((pmix_app_t *) dst->array)[1].env;
                empty = ((pmix_app_t *) dst->array)[0].env;
            } else if (PMIX_QUERY == types[t]) {
                list = ((pmix_query_t *) dst->array)[1].keys;
            } else {
                list = ((pmix_regattr_t *) dst->array)[1].description;
            }
        }
        if (3 != PMIx_Argv_count(list) || 0 != strcmp(list[2], "three") || NULL == empty ||
            NULL != empty[0]) {
            fprintf(stdout, "    %s, nothing refused: %s\n", PMIx_Data_type_string(types[t]),
                    PMIx_Error_string(rc));
            ok = false;
        }
        fa_refuse = -1;
        if (NULL != dst) {
            pmix_bfrops_base_tma_data_array_free(dst, &fa_tma);
        }
        if (0 != fa_live) {
            fprintf(stdout, "    %s: %d outstanding once freed\n",
                    PMIx_Data_type_string(types[t]), fa_live);
            ok = false;
        }
        fprintf(stdout, "    %s: %d requests\n", PMIx_Data_type_string(types[t]), n);
        report(PMIX_APP == types[t] ? "an array of apps reports a list it could not copy"
               : PMIX_QUERY == types[t] ? "an array of queries reports a list it could not copy"
                                        : "an array of regattrs reports a list it could not copy",
               ok);
    }

    ok = true;
    for (n = 0; n < 200; n++) {
        fa_refuse = n;
        fa_requests = 0;
        fa_live = 0;
        rcopy = NULL;
        rc = pmix_bfrops_base_tma_copy_regattr(&rcopy, &ra[0], PMIX_REGATTR, &fa_tma);
        if (fa_requests <= n) {
            break;
        }
        if (PMIX_SUCCESS == rc || NULL != rcopy || 0 != fa_live) {
            fprintf(stdout, "    request %d refused: %s, %d outstanding\n", n,
                    PMIx_Error_string(rc), fa_live);
            ok = false;
        }
    }
    fa_refuse = -1;
    ok = ok && PMIX_SUCCESS == rc && NULL != rcopy && 3 == PMIx_Argv_count(rcopy->description);
    pmix_bfrops_base_tma_regattr_free(rcopy, 1, &fa_tma);
    report("a lone regattr reports a list it could not copy", ok && 0 == fa_live);
}

/* The size of an array is that of its elements and of what they hold, for
 * every type that holds something. Arrays of these had no size at all */
static int measures(pmix_data_type_t type, void *array, size_t least)
{
    pmix_data_array_t da;
    pmix_value_t val;
    size_t sz = 12345;
    pmix_status_t rc;

    memset(&da, 0, sizeof(da));
    da.type = type;
    da.size = 1;
    da.array = array;
    val.type = PMIX_DATA_ARRAY;
    val.data.darray = &da;
    rc = PMIx_Value_get_size(&val, &sz);
    if (PMIX_SUCCESS != rc || sz < least || sz > least + 4096) {
        fprintf(stdout, "    %s: %s, %zu for an element of %zu\n", PMIx_Data_type_string(type),
                PMIx_Error_string(rc), sz, least);
        return 0;
    }
    da.size = 0;
    da.array = NULL;
    rc = PMIx_Value_get_size(&val, &sz);
    if (PMIX_SUCCESS != rc || sz > 4096) {
        fprintf(stdout, "    %s: %s, %zu for no elements\n", PMIx_Data_type_string(type),
                PMIx_Error_string(rc), sz);
        return 0;
    }
    return 1;
}

static void test_sizes_count_what_elements_hold(void)
{
    const size_t big = 100000;
    char *text = (char *) malloc(big), *argv[2] = {text, NULL};
    pmix_value_t val;
    pmix_info_t info[2];
    pmix_app_t app;
    pmix_query_t qry;
    pmix_kval_t kv;
    pmix_pdata_t pd;
    pmix_buffer_t buf;
    pmix_cmd_t cmd = 0;
    pmix_data_array_t inner;
    int ok = 1;

    memset(text, 'x', big - 1);
    text[big - 1] = '\0';
    PMIX_VALUE_LOAD(&val, text, PMIX_STRING);
    PMIX_INFO_LOAD(&info[0], "bfut.big", text, PMIX_STRING);
    PMIX_INFO_CONSTRUCT(&info[1]);

    ok &= measures(PMIX_VALUE, &val, big);
    memset(&inner, 0, sizeof(inner));
    inner.type = PMIX_VALUE;
    inner.size = 1;
    inner.array = &val;
    ok &= measures(PMIX_DATA_ARRAY, &inner, big);
    ok &= measures(PMIX_INFO, info, big);
    PMIX_APP_CONSTRUCT(&app);
    app.cmd = text;
    app.argv = argv;
    app.env = argv;
    app.info = info;
    app.ninfo = 2;
    ok &= measures(PMIX_APP, &app, 4 * big);
    PMIX_QUERY_CONSTRUCT(&qry);
    qry.keys = argv;
    qry.qualifiers = info;
    qry.nqual = 2;
    ok &= measures(PMIX_QUERY, &qry, 2 * big);
    PMIX_CONSTRUCT(&kv, pmix_kval_t);
    kv.key = (char *) "bfut.big";
    kv.value = &val;
    ok &= measures(PMIX_KVAL, &kv, big);
    PMIX_PDATA_CONSTRUCT(&pd);
    pd.value = val;
    ok &= measures(PMIX_PDATA, &pd, big);
    PMIX_CONSTRUCT(&buf, pmix_buffer_t);
    buf.bytes_used = big;
    ok &= measures(PMIX_BUFFER, &buf, big);
    ok &= measures(PMIX_COMMAND, &cmd, sizeof(cmd));

    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_VALUE_DESTRUCT(&val);
    free(text);
    report("the size of an array counts what its elements hold", ok);
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    (void) argc;
    (void) argv;

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "\n=== bfrops data-array unit tests ===\n\n");

    test_construct_every_type();
    test_size_tables_every_type();
    test_pack_unpack_every_type();
    test_copy_every_type();
    test_uncopyable_cpuset_array_declines_cleanly();
    test_undef_array_keeps_the_stream_in_step();
    test_null_darray_value_keeps_the_stream_in_step();
    test_untyped_descriptor_per_release();
    test_data_buffer_roundtrip_is_readable();
    test_unpacked_info_is_not_persistent();
    test_kval_array_with_empty_elements();
    test_populated_array_contents_survive();
    test_scalar_xfer_every_type();
    test_named_values_keep_their_contents();
    test_node_pid_value_xfer();
    test_regattr_type_survives_pack();
    test_array_comparison();
    test_string_lists_report_a_failed_copy();
    test_sizes_count_what_elements_hold();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
