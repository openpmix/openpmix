/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for the src/hwloc datatype layer: pack/unpack, copy, print,
 * and size of pmix_topology_t (PMIX_TOPO) and pmix_cpuset_t
 * (PMIX_PROC_CPUSET), plus PMIx_Get_relative_locality. These exercise the
 * public PMIx entry points that route into src/hwloc.
 *
 * The topology tests are run twice: once against the machine's own
 * (this-system) topology, and once against each synthetic topology XML in
 * PMIX_TEST_TOPO_DIR (test/topologies), so the pack/unpack/print/size code
 * is exercised against machine shapes other than the one the test happens
 * to run on. The topology pack/unpack path is the one that matters most:
 * the support flags now ride inside the exported XML (recovered on the far
 * side via HWLOC_TOPOLOGY_FLAG_IMPORT_SUPPORT) rather than being hand-
 * serialized as raw struct bytes, so the round-trip must faithfully
 * reproduce the topology structure.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/base/base.h"
#include "src/util/pmix_printf.h"
#include "src/hwloc/pmix_hwloc.h"

#include <hwloc.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pmix_server_module_t mymodule = {
    .client_connected = NULL,
    .client_finalized = NULL,
    .abort = NULL,
    .fence_nb = NULL,
    .direct_modex = NULL,
    .publish = NULL,
    .lookup = NULL,
    .unpublish = NULL,
    .spawn = NULL,
    .connect = NULL,
    .disconnect = NULL,
    .register_events = NULL,
    .deregister_events = NULL,
    .notify_event = NULL,
    .query = NULL,
    .tool_connected = NULL,
    .log = NULL,
    .allocate = NULL,
    .job_control = NULL,
    .monitor = NULL,
    .group = NULL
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

/* Load a topology from an XML file into a pmix_topology_t, as a plain
 * (non-this-system) topology. Returns 0 on success, -1 on failure. */
static int load_topo_file(const char *path, pmix_topology_t *topo)
{
    hwloc_topology_t t;

    if (0 != hwloc_topology_init(&t)) {
        return -1;
    }
    if (0 != hwloc_topology_set_xml(t, path)) {
        hwloc_topology_destroy(t);
        return -1;
    }
    /* keep the I/O objects: pmix_hwloc.c loads every topology with
     * HWLOC_TYPE_FILTER_KEEP_IMPORTANT, and without it the imported topology
     * has no OS devices at all - which silently turns the device-distance
     * cases into no-ops */
    (void) hwloc_topology_set_io_types_filter(t, HWLOC_TYPE_FILTER_KEEP_IMPORTANT);
    (void) hwloc_topology_set_flags(t, HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED);
    if (0 != hwloc_topology_load(t)) {
        hwloc_topology_destroy(t);
        return -1;
    }
    topo->source = strdup("hwloc");
    topo->topology = (void *) t;
    return 0;
}

/* ------------------------------------------------------------------ */
/* topology pack / unpack                                              */
/* ------------------------------------------------------------------ */

/* Pack a topology, unpack it into a fresh object, and confirm the
 * reconstructed topology matches the original structurally. This is the
 * direct test of the XML-carries-the-support-flags change. */
static void test_topology_pack_unpack(pmix_topology_t *topo, const char *label)
{
    pmix_topology_t dst = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t count;
    char name[256];
    int ok = 0;

    snprintf(name, sizeof(name), "topology pack/unpack preserves structure [%s]", label);
    PMIx_Data_buffer_construct(&buf);

    rc = PMIx_Data_pack(NULL, &buf, topo, 1, PMIX_TOPO);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    pack failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }

    count = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &dst, &count, PMIX_TOPO);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    unpack failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }

    if (NULL == dst.source || 0 != strncasecmp(dst.source, "hwloc", 5)) {
        fprintf(stdout, "    unpacked topology has unexpected source: %s\n",
                (NULL == dst.source) ? "(null)" : dst.source);
        goto cleanup;
    }
    if (NULL == dst.topology) {
        fprintf(stdout, "    unpacked topology is NULL\n");
        goto cleanup;
    }

    /* structural comparison against the original */
    hwloc_topology_t a = (hwloc_topology_t) topo->topology;
    hwloc_topology_t b = (hwloc_topology_t) dst.topology;
    if (hwloc_topology_get_depth(a) != hwloc_topology_get_depth(b)) {
        fprintf(stdout, "    depth mismatch: orig=%d unpacked=%d\n",
                hwloc_topology_get_depth(a), hwloc_topology_get_depth(b));
        goto cleanup;
    }
    int puda = hwloc_get_type_depth(a, HWLOC_OBJ_PU);
    int pudb = hwloc_get_type_depth(b, HWLOC_OBJ_PU);
    if (hwloc_get_nbobjs_by_depth(a, puda) != hwloc_get_nbobjs_by_depth(b, pudb)) {
        fprintf(stdout, "    PU count mismatch: orig=%u unpacked=%u\n",
                hwloc_get_nbobjs_by_depth(a, puda), hwloc_get_nbobjs_by_depth(b, pudb));
        goto cleanup;
    }
    ok = 1;

cleanup:
    PMIx_Topology_destruct(&dst);
    PMIx_Data_buffer_destruct(&buf);
    report(name, ok);
}

/* Pack several topologies into one buffer and unpack them all - guards
 * against buffer desync (the failure mode of the old raw-struct support
 * serialization when peers disagreed on struct sizes). */
static void test_topology_pack_unpack_multiple(pmix_topology_t *topo, const char *label)
{
    const int N = 3;
    pmix_topology_t dst[3];
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t count;
    char name[256];
    int i, ok = 1;

    snprintf(name, sizeof(name), "multiple topologies pack/unpack without desync [%s]", label);
    for (i = 0; i < N; i++) {
        pmix_topology_t t = PMIX_TOPOLOGY_STATIC_INIT;
        dst[i] = t;
    }
    PMIx_Data_buffer_construct(&buf);

    for (i = 0; i < N; i++) {
        rc = PMIx_Data_pack(NULL, &buf, topo, 1, PMIX_TOPO);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    pack[%d] failed: %s\n", i, PMIx_Error_string(rc));
            ok = 0;
            goto cleanup;
        }
    }
    for (i = 0; i < N; i++) {
        count = 1;
        rc = PMIx_Data_unpack(NULL, &buf, &dst[i], &count, PMIX_TOPO);
        if (PMIX_SUCCESS != rc) {
            fprintf(stdout, "    unpack[%d] failed: %s\n", i, PMIx_Error_string(rc));
            ok = 0;
            goto cleanup;
        }
        if (NULL == dst[i].topology) {
            fprintf(stdout, "    unpack[%d] produced NULL topology\n", i);
            ok = 0;
            goto cleanup;
        }
    }

cleanup:
    for (i = 0; i < N; i++) {
        PMIx_Topology_destruct(&dst[i]);
    }
    PMIx_Data_buffer_destruct(&buf);
    report(name, ok);
}

/* ------------------------------------------------------------------ */
/* topology print                                                      */
/* ------------------------------------------------------------------ */

/* The local topology is this-system, so support is available and the root
 * machine object must render the bind-support lines. */
static void test_topology_print_local(pmix_topology_t *topo)
{
    char *output = NULL;
    pmix_status_t rc;
    int ok = 0;

    rc = PMIx_Data_print(&output, NULL, topo, PMIX_TOPO);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    print failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }
    if (NULL != output && '\0' != output[0] &&
        NULL != strstr(output, "Type:") &&
        NULL != strstr(output, "Bind CPU")) {
        ok = 1;
    } else {
        fprintf(stdout, "    print output missing expected content\n");
    }

cleanup:
    free(output);
    report("topology print renders machine + bind support [local]", ok);
}

/* A topology loaded from an older XML export is neither this-system nor
 * carries importable support, so print must render cleanly and report bind
 * support as "not available" rather than emit misleading values. This is
 * the deterministic exercise of the "not available" branch. */
static void test_topology_print_imported(pmix_topology_t *topo, const char *label)
{
    char *output = NULL;
    pmix_status_t rc;
    char name[256];
    int ok = 0;

    snprintf(name, sizeof(name), "imported topology prints, bind support not available [%s]", label);
    rc = PMIx_Data_print(&output, NULL, topo, PMIX_TOPO);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    print failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }
    if (NULL != output && '\0' != output[0] &&
        NULL != strstr(output, "Type:") &&
        NULL != strstr(output, "not available")) {
        ok = 1;
    } else {
        fprintf(stdout, "    print output missing expected content\n");
    }

cleanup:
    free(output);
    report(name, ok);
}

/* ------------------------------------------------------------------ */
/* size                                                                */
/* ------------------------------------------------------------------ */

static void test_topology_get_size(pmix_topology_t *topo, const char *label)
{
    pmix_value_t val;
    size_t sz = 0;
    char name[256];
    int ok = 0;

    snprintf(name, sizeof(name), "topology size is reported [%s]", label);
    PMIX_VALUE_CONSTRUCT(&val);
    val.type = PMIX_TOPO;
    val.data.topo = topo;

    if (PMIX_SUCCESS == PMIx_Value_get_size(&val, &sz) && 0 < sz) {
        ok = 1;
    } else {
        fprintf(stdout, "    get_size returned sz=%zu\n", sz);
    }
    /* do not destruct val: data.topo aliases a topology owned elsewhere */
    report(name, ok);
}

/* ------------------------------------------------------------------ */
/* cpuset pack / unpack / copy                                         */
/* ------------------------------------------------------------------ */

static void test_cpuset_pack_unpack(void)
{
    pmix_cpuset_t src, dst;
    pmix_data_buffer_t buf;
    pmix_status_t rc;
    int32_t count;
    int ok = 0;

    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));
    PMIx_Data_buffer_construct(&buf);

    rc = PMIx_Parse_cpuset_string("hwloc:0-3", &src);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    parse_cpuset_string failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }

    rc = PMIx_Data_pack(NULL, &buf, &src, 1, PMIX_PROC_CPUSET);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    pack failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }
    count = 1;
    rc = PMIx_Data_unpack(NULL, &buf, &dst, &count, PMIX_PROC_CPUSET);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    unpack failed: %s\n", PMIx_Error_string(rc));
        goto cleanup;
    }

    if (NULL != dst.source && 0 == strncasecmp(dst.source, "hwloc", 5) &&
        NULL != dst.bitmap &&
        hwloc_bitmap_isequal((hwloc_bitmap_t) src.bitmap, (hwloc_bitmap_t) dst.bitmap)) {
        ok = 1;
    } else {
        fprintf(stdout, "    cpuset content mismatch after unpack\n");
    }

cleanup:
    PMIx_Cpuset_destruct(&src);
    PMIx_Cpuset_destruct(&dst);
    PMIx_Data_buffer_destruct(&buf);
    report("cpuset pack/unpack round-trip", ok);
}

static void test_cpuset_copy(void)
{
    pmix_value_t vsrc, vdst;
    int ok = 0;

    PMIX_VALUE_CONSTRUCT(&vsrc);
    PMIX_VALUE_CONSTRUCT(&vdst);

    vsrc.type = PMIX_PROC_CPUSET;
    vsrc.data.cpuset = PMIx_Cpuset_create(1);
    if (NULL == vsrc.data.cpuset) {
        report("cpuset deep-copy (alloc)", 0);
        goto cleanup;
    }
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:2-5", vsrc.data.cpuset)) {
        report("cpuset deep-copy (setup)", 0);
        goto cleanup;
    }

    if (PMIX_SUCCESS != PMIx_Value_xfer(&vdst, &vsrc)) {
        report("cpuset deep-copy (xfer)", 0);
        goto cleanup;
    }

    if (PMIX_PROC_CPUSET == vdst.type && NULL != vdst.data.cpuset &&
        NULL != vdst.data.cpuset->bitmap &&
        vdst.data.cpuset->bitmap != vsrc.data.cpuset->bitmap &&
        hwloc_bitmap_isequal((hwloc_bitmap_t) vsrc.data.cpuset->bitmap,
                             (hwloc_bitmap_t) vdst.data.cpuset->bitmap)) {
        ok = 1;
    } else {
        fprintf(stdout, "    copied cpuset does not match / is not a deep copy\n");
    }

cleanup:
    PMIX_VALUE_DESTRUCT(&vsrc);
    PMIX_VALUE_DESTRUCT(&vdst);
    report("cpuset is deep-copied by PMIx_Value_xfer", ok);
}

/* PMIx_Value_get_size on a PMIX_PROC_CPUSET must report the storage the
 * cpuset actually carries. It used to ignore the cpuset entirely and measure
 * hwloc_bitmap_weight() of a FILLED bitmap - which is infinitely set, so
 * hwloc returns -1, which became SIZE_MAX on the way into a size_t and then
 * wrapped when the caller added sizeof(pmix_cpuset_t). Two different cpusets
 * therefore reported the same absurd size, and the data_array size walker in
 * bfrops overflowed its running total. Assert both properties: the size is
 * sane, and it tracks the content. */
static void test_cpuset_get_size(void)
{
    pmix_value_t val;
    pmix_cpuset_t small, big;
    size_t szsmall = 0, szbig = 0;
    int ok = 0;

    PMIX_CPUSET_CONSTRUCT(&small);
    PMIX_CPUSET_CONSTRUCT(&big);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0", &small) ||
        PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-7,16-23,64-71", &big)) {
        report("cpuset size is finite and tracks content (setup)", 0);
        goto cleanup;
    }

    PMIX_VALUE_CONSTRUCT(&val);
    val.type = PMIX_PROC_CPUSET;
    val.data.cpuset = &small;
    if (PMIX_SUCCESS != PMIx_Value_get_size(&val, &szsmall)) {
        fprintf(stdout, "    get_size(small) failed\n");
        goto cleanup;
    }
    val.data.cpuset = &big;
    if (PMIX_SUCCESS != PMIx_Value_get_size(&val, &szbig)) {
        fprintf(stdout, "    get_size(big) failed\n");
        goto cleanup;
    }

    /* PMIx_Value_get_size reports the value struct plus the type's own
     * storage, so the floor is sizeof(pmix_value_t) + sizeof(pmix_cpuset_t).
     * The load-bearing assertion is szbig > szsmall: the old code returned the
     * same (wrapped) number for every cpuset, so any test that only bounded
     * one measurement would have passed against it. */
    if (szsmall > sizeof(pmix_value_t) + sizeof(pmix_cpuset_t) &&
        szbig > szsmall && szbig < 4096) {
        ok = 1;
    } else {
        fprintf(stdout, "    implausible sizes: small=%zu big=%zu (floor=%zu)\n",
                szsmall, szbig, sizeof(pmix_value_t) + sizeof(pmix_cpuset_t));
    }

cleanup:
    PMIX_CPUSET_DESTRUCT(&small);
    PMIX_CPUSET_DESTRUCT(&big);
    report("cpuset size is finite and tracks content", ok);
}

/* An unbound cpuset packs as a NULL string, so it adds nothing beyond the
 * struct - but it must still be reported, not treated as an error. */
static void test_cpuset_get_size_unbound(void)
{
    pmix_value_t val;
    pmix_cpuset_t cpuset;
    size_t want = sizeof(pmix_value_t) + sizeof(pmix_cpuset_t);
    size_t sz = SIZE_MAX;
    int ok;

    PMIX_CPUSET_CONSTRUCT(&cpuset);
    cpuset.source = strdup("hwloc");
    cpuset.bitmap = NULL;

    PMIX_VALUE_CONSTRUCT(&val);
    val.type = PMIX_PROC_CPUSET;
    val.data.cpuset = &cpuset;

    ok = (PMIX_SUCCESS == PMIx_Value_get_size(&val, &sz) && sz == want);
    if (!ok) {
        fprintf(stdout, "    unbound cpuset size=%zu (want %zu)\n", sz, want);
    }
    free(cpuset.source);
    report("unbound cpuset reports just the struct size", ok);
}

/* ------------------------------------------------------------------ */
/* parse_cpuset_string edge cases                                      */
/* ------------------------------------------------------------------ */

/* PMIx_Parse_cpuset_string hands its arguments straight through to
 * src/hwloc with no screening of its own, so anything a caller can pass has
 * to be handled here. A NULL string used to reach strchr and crash. */
static void test_cpuset_parse_bad_input(void)
{
    pmix_cpuset_t cpuset;
    pmix_status_t rc;
    int ok;

    PMIX_CPUSET_CONSTRUCT(&cpuset);
    rc = PMIx_Parse_cpuset_string(NULL, &cpuset);
    ok = (PMIX_SUCCESS != rc);
    report("parse_cpuset_string rejects a NULL string, not dereferenced", ok);

    rc = PMIx_Parse_cpuset_string("hwloc:0-3", NULL);
    ok = (PMIX_SUCCESS != rc);
    report("parse_cpuset_string rejects a NULL cpuset, not dereferenced", ok);

    /* no delimiter at all */
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    rc = PMIx_Parse_cpuset_string("no-delimiter-here", &cpuset);
    ok = (PMIX_SUCCESS != rc);
    report("parse_cpuset_string rejects a string with no delimiter", ok);

    /* whatever the prefix says, the list is hwloc's - and the prefix may
     * carry hwloc's version */
    {
        /* a version number past the largest processor index: hwloc would
         * read any smaller one in the list, and its own list reader
         * happens to step over "2.12.2:" */
        const char *strs[] = {"someoneelse:5", "hwloc:9999999.0:5", "HWLOC:5"};
        hwloc_bitmap_t want = hwloc_bitmap_alloc();

        hwloc_bitmap_set(want, 5);
        for (size_t k = 0; k < sizeof(strs) / sizeof(strs[0]); k++) {
            PMIX_CPUSET_CONSTRUCT(&cpuset);
            rc = PMIx_Parse_cpuset_string(strs[k], &cpuset);
            ok = (PMIX_SUCCESS == rc && NULL != cpuset.bitmap && NULL != cpuset.source &&
                  0 == strcmp("hwloc", cpuset.source) &&
                  hwloc_bitmap_isequal(want, (hwloc_bitmap_t) cpuset.bitmap));
            if (!ok) {
                fprintf(stdout, "    \"%s\" gave rc=%s\n", strs[k], PMIx_Error_string(rc));
            }
            report("parse_cpuset_string reads any prefix as hwloc's", ok);
            PMIX_CPUSET_DESTRUCT(&cpuset);
        }
        hwloc_bitmap_free(want);
    }

    /* a source the caller set is theirs: kept, not replaced (it leaked) */
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    {
        char *mine = strdup("mine");

        cpuset.source = mine;
        rc = PMIx_Parse_cpuset_string("hwloc:1", &cpuset);
        ok = (PMIX_SUCCESS == rc && mine == cpuset.source && NULL != cpuset.bitmap);
        report("parse_cpuset_string keeps a source the caller set", ok);
        PMIX_CPUSET_DESTRUCT(&cpuset);

        /* and a failed parse leaves it with the caller */
        PMIX_CPUSET_CONSTRUCT(&cpuset);
        mine = strdup("mine");
        cpuset.source = mine;
        rc = PMIx_Parse_cpuset_string("hwloc:not-a-bitmap", &cpuset);
        ok = (PMIX_SUCCESS != rc && mine == cpuset.source && NULL == cpuset.bitmap);
        report("a failed parse leaves a source the caller set alone", ok);
        free(mine);
    }

    /* except the library's flat form, which would call the bitmap a string */
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    cpuset.source = (char *) PMIX_HWLOC_FLAT_SOURCE;
    rc = PMIx_Parse_cpuset_string("hwloc:1", &cpuset);
    ok = (PMIX_ERR_BAD_PARAM == rc && NULL == cpuset.bitmap);
    report("parse_cpuset_string refuses a cpuset labeled with the flat form", ok);

    /* a well-formed prefix with an unparseable payload must leave nothing
     * half-built behind - the caller has no reason to destruct after an
     * error, so anything allocated here would simply leak */
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    rc = PMIx_Parse_cpuset_string("hwloc:not-a-bitmap", &cpuset);
    if (PMIX_SUCCESS == rc) {
        /* hwloc tolerated it; nothing to assert about the failure path */
        PMIX_CPUSET_DESTRUCT(&cpuset);
        ok = 1;
    } else {
        ok = (NULL == cpuset.bitmap && NULL == cpuset.source);
        if (!ok) {
            fprintf(stdout, "    failed parse left bitmap=%p source=%p behind\n",
                    cpuset.bitmap, (void *) cpuset.source);
        }
    }
    report("a failed parse leaves no allocation behind", ok);
}

/* ------------------------------------------------------------------ */
/* processor indices in a cpuset list are bounded                     */
/* ------------------------------------------------------------------ */

/* hwloc sizes a bitmap by the largest index it is handed, so every list
 * string is screened against pmix_hwloc_max_cpu_index (default 65535)
 * first - on the wire, in PMIx_Parse_cpuset_string and in a locality
 * string. Indices up to the limit, and an open-ended "N-" range, still
 * parse. */
static bool cpuset_round_trip(unsigned idx)
{
    pmix_cpuset_t src, dst;
    pmix_data_buffer_t buf;
    int32_t count = 1;
    bool ok;

    PMIX_CPUSET_CONSTRUCT(&src);
    PMIX_CPUSET_CONSTRUCT(&dst);
    PMIx_Data_buffer_construct(&buf);
    src.source = strdup("hwloc");
    src.bitmap = hwloc_bitmap_alloc();
    hwloc_bitmap_set((hwloc_bitmap_t) src.bitmap, 0);
    hwloc_bitmap_set((hwloc_bitmap_t) src.bitmap, idx);
    ok = (PMIX_SUCCESS == PMIx_Data_pack(NULL, &buf, &src, 1, PMIX_PROC_CPUSET) &&
          PMIX_SUCCESS == PMIx_Data_unpack(NULL, &buf, &dst, &count, PMIX_PROC_CPUSET) &&
          NULL != dst.bitmap &&
          hwloc_bitmap_isequal((hwloc_bitmap_t) src.bitmap, (hwloc_bitmap_t) dst.bitmap));
    PMIx_Cpuset_destruct(&src);
    PMIx_Cpuset_destruct(&dst);
    PMIx_Data_buffer_destruct(&buf);
    return ok;
}

static bool parses(const char *spec)
{
    pmix_cpuset_t cpuset;
    pmix_status_t rc;

    PMIX_CPUSET_CONSTRUCT(&cpuset);
    rc = PMIx_Parse_cpuset_string(spec, &cpuset);
    if (PMIX_SUCCESS == rc) {
        PMIx_Cpuset_destruct(&cpuset);
        return true;
    }
    return false;
}

static void test_cpuset_index_limit(void)
{
    pmix_locality_t loc = 0;
    pmix_status_t rc;

    report("cpuset index at the limit survives pack/unpack", cpuset_round_trip(65535));
    report("cpuset index past the limit is refused on unpack", !cpuset_round_trip(65536));

    report("parse accepts indices up to the limit", parses("hwloc:0-3,65535"));
    report("parse accepts an open-ended range", parses("hwloc:5-"));
    report("parse refuses an index past the limit", !parses("hwloc:0,4294967294"));
    report("parse refuses a range ending past the limit", !parses("hwloc:0-65536"));
    report("parse refuses a hex index past the limit", !parses("hwloc:0x10000"));
    report("parse refuses a negative index", !parses("hwloc:0,-1"));

    /* and so is how many processors a list names in all: hwloc sets the
     * bits of a range again each time it is named */
    report("parse accepts every index once", parses("hwloc:0-65535"));
    report("parse accepts every index once, in two ranges", parses("hwloc:0-9,10-65535"));
    report("parse refuses every index and one more", !parses("hwloc:0-65535,7"));
    report("parse refuses every index and one more, the other way round",
           !parses("hwloc:7,0-65535"));
    report("parse refuses a range named twice", !parses("hwloc:0-40000,0-40000"));
    report("parse accepts a small range named twice", parses("hwloc:0-3,0-3"));
    report("parse counts a range that runs backwards as empty",
           parses("hwloc:65535-0,0-65535"));
    report("parse accepts an open-ended range after others", parses("hwloc:0-65534,65535-"));

    rc = PMIx_Get_relative_locality("NM4294967294:CR0", "NM4294967294:CR0", &loc);
    report("relative locality skips a token past the limit",
           PMIX_SUCCESS != rc || !(loc & PMIX_LOCALITY_SHARE_NUMA));
}

/* The bitmap of a received cpuset is charged to its unpack before it is
 * allocated: an index at the limit takes 8 KiB, whatever the length of
 * the list naming it. An array of them unpacks when the size limit is
 * exactly what the bitmaps take, and not when it is one byte less. */
static void test_cpuset_array_limit(void)
{
    enum { N = 16 };
    const size_t need = N * ((65535 + 1) / 8);
    pmix_cpuset_t src[N], dst[N];
    pmix_data_buffer_t buf;
    pmix_status_t rc[2] = {PMIX_ERROR, PMIX_ERROR};
    size_t saved = pmix_bfrops_globals.max_unpack_size;
    int32_t count;
    int n, t;

    for (n = 0; n < N; n++) {
        PMIX_CPUSET_CONSTRUCT(&src[n]);
        src[n].source = strdup("hwloc");
        src[n].bitmap = hwloc_bitmap_alloc();
        hwloc_bitmap_set((hwloc_bitmap_t) src[n].bitmap, 65535);
    }
    for (t = 0; t < 2; t++) {
        for (n = 0; n < N; n++) {
            PMIX_CPUSET_CONSTRUCT(&dst[n]);
        }
        PMIx_Data_buffer_construct(&buf);
        if (PMIX_SUCCESS == PMIx_Data_pack(NULL, &buf, src, N, PMIX_PROC_CPUSET)) {
            count = N;
            pmix_bfrops_globals.max_unpack_size = need - t;
            rc[t] = PMIx_Data_unpack(NULL, &buf, dst, &count, PMIX_PROC_CPUSET);
            pmix_bfrops_globals.max_unpack_size = saved;
        }
        PMIx_Data_buffer_destruct(&buf);
        for (n = 0; n < N; n++) {
            PMIx_Cpuset_destruct(&dst[n]);
        }
    }
    for (n = 0; n < N; n++) {
        PMIx_Cpuset_destruct(&src[n]);
    }
    report("an array of cpusets within the size limit unpacks", PMIX_SUCCESS == rc[0]);
    report("an array of cpusets past the size limit is refused",
           PMIX_ERR_UNPACK_FAILURE == rc[1]);
}

/* ------------------------------------------------------------------ */
/* what a topology's XML may hold                                      */
/* ------------------------------------------------------------------ */

#define XML_HEAD "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" \
                 "<!DOCTYPE topology SYSTEM \"hwloc2.dtd\">\n"

static bool xml_ok(const char *xml)
{
    return pmix_hwloc_xml_ok(xml, strlen(xml) + 1);
}

/* "depth" elements, each inside the one before */
static bool nested_ok(int depth, bool closed)
{
    size_t len = strlen(XML_HEAD) + 8 * (size_t) depth + 1;
    char *xml = malloc(len);
    bool ret;
    int n;

    snprintf(xml, len, "%s", XML_HEAD);
    for (n = 1; n < depth; n++) {
        strncat(xml, "<a>", len - strlen(xml) - 1);
    }
    strncat(xml, closed ? "<a/>" : "<a></a>", len - strlen(xml) - 1);
    for (n = 1; n < depth; n++) {
        strncat(xml, "</a>", len - strlen(xml) - 1);
    }
    ret = xml_ok(xml);
    free(xml);
    return ret;
}

/* Pack a real topology whose machine holds "n" nested Misc objects, and
 * say how its unpack ends. The topology and machine elements are two
 * levels more. */
static pmix_status_t unpack_nested_misc(int n)
{
    pmix_topology_t src = PMIX_TOPOLOGY_STATIC_INIT, dst = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_data_buffer_t buf;
    hwloc_topology_t t;
    hwloc_obj_t obj;
    pmix_status_t rc = PMIX_ERROR;
    int32_t count = 1;

    if (0 != hwloc_topology_init(&t)) {
        return PMIX_ERROR;
    }
    PMIx_Data_buffer_construct(&buf);
    if (0 != hwloc_topology_set_synthetic(t, "pack:1 core:1 pu:1") ||
        0 != hwloc_topology_set_type_filter(t, HWLOC_OBJ_MISC, HWLOC_TYPE_FILTER_KEEP_ALL) ||
        0 != hwloc_topology_load(t)) {
        goto done;
    }
    for (obj = hwloc_get_root_obj(t); 0 < n && NULL != obj; n--) {
        obj = hwloc_topology_insert_misc_object(t, obj, "m");
    }
    if (NULL == obj) {
        goto done;
    }
    src.source = (char *) "hwloc";
    src.topology = t;
    rc = PMIx_Data_pack(NULL, &buf, &src, 1, PMIX_TOPO);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_Data_unpack(NULL, &buf, &dst, &count, PMIX_TOPO);
        PMIx_Topology_destruct(&dst);
    }
done:
    PMIx_Data_buffer_destruct(&buf);
    hwloc_topology_destroy(t);
    return rc;
}

#define XML_CPUSETS  "cpuset=\"0x1\" complete_cpuset=\"0x1\""
#define XML_NODESETS "nodeset=\"0x1\" complete_nodeset=\"0x1\""

static void test_topology_xml_limits(void)
{
    static const struct {
        const char *what;
        const char *xml;
        bool ok;
    } cases[] = {
        {"both headers hwloc writes pass", XML_HEAD "<topology version=\"2.0\"></topology>", true},
        {"the v1 header passes",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE topology SYSTEM \"hwloc.dtd\">\n"
         "<topology></topology>", true},
        {"no header passes", "<topology></topology>", true},
        {"escapes and an apostrophe in a value pass",
         "<a><info name=\"n\" value=\"&lt;Vendor's &quot;x&quot;&gt; / y\"/></a>", true},
        {"the largest object count passes", "<a><d nbobjs=\"65535\"/></a>", true},
        {"an object count of 0 passes", "<a><d nbobjs=\"0\"/></a>", true},
        {"an object count past the limit is refused", "<a><d nbobjs=\"65536\"/></a>", false},
        {"a far larger object count is refused",
         "<a><d nbobjs=\"18446744073709551617\"/></a>", false},
        {"a negative object count is refused", "<a><d nbobjs=\"-1\"/></a>", false},
        {"an object count with a sign is refused", "<a><d nbobjs=\"+1\"/></a>", false},
        {"an empty object count is refused", "<a><d nbobjs=\"\"/></a>", false},
        {"an object count in character references is refused",
         "<a><d nbobjs=\"&#54;5536\"/></a>", false},
        {"an object count is found past other attributes",
         "<a><d type=\"PU\" nbobjs=\"65536\" kind=\"5\"/></a>", false},
        {"an object count with spaces around its '=' is found",
         "<a><d nbobjs \n=\t \"65536\"/></a>", false},
        {"a second object count is checked", "<a><d nbobjs=\"2\" nbobjs=\"65536\"/></a>", false},
        {"an object count with a namespace is checked",
         "<a><d x:nbobjs=\"65536\"/></a>", false},
        {"a PU index at the limit passes",
         "<a><object type=\"PU\" os_index=\"65535\" " XML_CPUSETS "/></a>", true},
        {"a PU index past the limit is refused",
         "<a><object type=\"PU\" os_index=\"65536\" " XML_CPUSETS "/></a>", false},
        {"a PU index given before the type is checked",
         "<a><object os_index=\"65536\" type=\"PU\" " XML_CPUSETS "/></a>", false},
        {"a PU index in character references is refused",
         "<a><object type=\"PU\" " XML_CPUSETS " os_index=\"&#54;5536\"/></a>", false},
        {"a type in character references is checked",
         "<a><object type=\"&#80;U\" os_index=\"65536\" " XML_CPUSETS "/></a>", false},
        {"a type in lower case is checked",
         "<a><object type=\"pu\" os_index=\"65536\" " XML_CPUSETS "/></a>", false},
        {"a second type is checked",
         "<a><object type=\"Bridge\" type=\"PU\" os_index=\"65536\" " XML_CPUSETS "/></a>", false},
        {"a first type is checked",
         "<a><object type=\"PU\" type=\"Bridge\" os_index=\"65536\" " XML_CPUSETS "/></a>", false},
        {"a first index is checked",
         "<a><object type=\"PU\" os_index=\"65536\" os_index=\"1\" " XML_CPUSETS "/></a>", false},
        {"a NUMA node index at the limit passes",
         "<a><object type=\"NUMANode\" os_index=\"65535\" " XML_CPUSETS " " XML_NODESETS "/></a>", true},
        {"a NUMA node index past the limit is refused",
         "<a><object type=\"NUMANode\" os_index=\"65536\" " XML_CPUSETS " " XML_NODESETS "/></a>", false},
        {"a NUMA node by its short name is checked",
         "<a><object type=\"node\" os_index=\"65536\" " XML_CPUSETS " " XML_NODESETS "/></a>", false},
        {"a PU with no index is refused",
         "<a><object type=\"PU\" " XML_CPUSETS "/></a>", false},
        {"a NUMA node with no index is refused",
         "<a><x:object\ttype=\"NUMANode\" " XML_CPUSETS " " XML_NODESETS "></x:object></a>", false},
        {"a distances section of NUMA nodes needs no index",
         "<a><distances2 type=\"NUMANode\" nbobjs=\"2\"></distances2></a>", true},
        {"a package with no index passes",
         "<a><object type=\"Package\" " XML_CPUSETS "/></a>", true},
        {"a PU with no cpuset is refused",
         "<a><object type=\"PU\" os_index=\"0\"/></a>", false},
        {"a package with no cpuset is refused",
         "<a><object type=\"Package\" os_index=\"0\"/></a>", false},
        {"a cache with only nodesets is refused",
         "<a><object type=\"L2Cache\" " XML_NODESETS "/></a>", false},
        {"a NUMA node with no cpuset is refused",
         "<a><object type=\"NUMANode\" os_index=\"0\" " XML_NODESETS "/></a>", false},
        {"a NUMA node with no nodeset is refused",
         "<a><object type=\"NUMANode\" os_index=\"0\" " XML_CPUSETS "/></a>", false},
        {"a memory-side cache with no nodeset is refused",
         "<a><object type=\"MemCache\" " XML_CPUSETS "/></a>", false},
        {"a memory-side cache with both passes",
         "<a><object type=\"MemCache\" " XML_CPUSETS " " XML_NODESETS "/></a>", true},
        {"a cpuset with no complete one is refused",
         "<a><object type=\"Core\" cpuset=\"0x1\"/></a>", false},
        {"a complete cpuset alone is refused",
         "<a><object type=\"Core\" complete_cpuset=\"0x1\"/></a>", false},
        {"a nodeset with no complete one is refused",
         "<a><object type=\"Core\" " XML_CPUSETS " nodeset=\"0x1\"/></a>", false},
        {"a Misc object with half its sets is refused",
         "<a><object type=\"Misc\" cpuset=\"0x1\"/></a>", false},
        {"a Misc object with only nodesets is refused",
         "<a><object type=\"Misc\" " XML_NODESETS "/></a>", false},
        {"a Misc object with its cpusets passes",
         "<a><object type=\"Misc\" " XML_CPUSETS "/></a>", true},
        {"a Misc object with no sets passes",
         "<a><object type=\"Misc\"/></a>", true},
        {"a PCI device with no sets passes",
         "<a><object type=\"PCIDev\"/></a>", true},
        {"an OS device with no sets passes",
         "<a><object type=\"OSDev\"/></a>", true},
        {"a second type needs its cpuset",
         "<a><object type=\"Misc\" type=\"Core\"/></a>", false},
        {"an object with no type and no cpuset is refused",
         "<a><object os_index=\"0\"/></a>", false},
        {"an empty cpuset is not one",
         "<a><object type=\"Core\" cpuset=\"\" complete_cpuset=\"\"/></a>", false},
        {"a cpuset with a namespace is not one",
         "<a><object type=\"Core\" x:cpuset=\"0x1\" complete_cpuset=\"0x1\"/></a>", false},
        {"a cpuset with a space before its '=' is not one",
         "<a><object type=\"Core\" cpuset =\"0x1\" complete_cpuset=\"0x1\"/></a>", false},
        {"a cpuset past a name hwloc's reader stops at is not one",
         "<a><object type=\"Core\" X=\"1\" " XML_CPUSETS "/></a>", false},
        {"a cpuset past a reference hwloc's reader stops at is not one",
         "<a><object type=\"Core\" name=\"&#65;\" " XML_CPUSETS "/></a>", false},
        {"a cpuset past the references hwloc writes is one",
         "<a><object type=\"Core\" name=\"&lt;&amp;&#10;&quot;&gt;\" " XML_CPUSETS "/></a>", true},
        {"an index with a namespace is not one",
         "<a><object type=\"PU\" " XML_CPUSETS " x:os_index=\"0\"/></a>", false},
        {"a bridge index past the limit passes",
         "<a><object type=\"Bridge\" os_index=\"4194352\"/></a>", true},
        {"a subtype is not a type",
         "<a><object type=\"PCIDev\" os_index=\"4198400\" subtype=\"Node\"/></a>", true},
        {"a single-quoted value is refused", "<a><d nbobjs='65536'/></a>", false},
        {"'nbobjs' inside a value is not an object count",
         "<a><d name=\"nbobjs=65536\"/></a>", true},
        {"an element that is all quotes is refused", "<\"\">", false},
        {"an element that starts with '=' passes the scan", "<=\"5\"></>", true},
        {"a '>' inside a value is refused", "<a b=\">\"></a>", false},
        {"a '<' inside a value is refused", "<a b=\"<c>\"></a>", false},
        {"a '<' inside an element is refused", "<a <b></a>", false},
        {"a quote that no '=' comes before is refused", "<a \"b\"></a>", false},
        {"a comment is refused", "<a><!-- b --></a>", false},
        {"a CDATA section is refused", "<a><![CDATA[b]]></a>", false},
        {"a processing instruction is refused", "<a><?b?></a>", false},
        {"a '<' inside a header is refused",
         "<!DOCTYPE topology SYSTEM \"x\" <a>\n<a></a>", false},
        {"a single quote inside a header is refused",
         "<?xml version='1.0'?>\n<a></a>", false},
        {"a document type with no system identifier is refused",
         "<!DOCTYPE topology>\n<topology></topology>", false},
        {"an entity declaration is refused",
         "<!DOCTYPE topology SYSTEM \"x\" [<!ENTITY e \"x\">]>\n<a></a>", false},
        {"an internal subset is refused", "<!DOCTYPE topology SYSTEM \"x\" [ ]>\n<a></a>", false},
        {"an entity after a quoted '>' is refused",
         "<!DOCTYPE topology SYSTEM \">\" [<!ENTITY e \"x\">]>\n<a></a>", false},
        {"a header past the first element is refused",
         "<a></a><!DOCTYPE topology SYSTEM \"x\">", false},
        {"UTF-8 in lower case passes",
         "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<a></a>", true},
        {"another encoding is refused",
         "<?xml version=\"1.0\" encoding=\"UTF-16\"?>\n<a></a>", false},
        {"another encoding past a quoted '>' is refused",
         "<?xml version=\">\" encoding=\"UTF-7\"?>\n<a></a>", false},
        {"a byte order mark is refused", "\xef\xbb\xbf<a></a>", false},
        {"a close with nothing open is refused", "</a><a></a>", false},
        {"an element that does not end is refused", "<a></a", false},
        {"text with no element is refused", XML_HEAD, false},
        {"empty text is refused", "", false},
    };
    pmix_status_t rc;
    size_t n;

    for (n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        report(cases[n].what, cases[n].ok == xml_ok(cases[n].xml));
    }
    report("NULL is refused", !pmix_hwloc_xml_ok(NULL, 1));
    report("a zero length is refused", !pmix_hwloc_xml_ok("<a/>", 0));
    report("a NUL inside the text is refused", !pmix_hwloc_xml_ok("<a/>\0<a/>", 10));
    report("text with no NUL at its end is refused", !pmix_hwloc_xml_ok("<a/>", 4));
    report("a length past the end of the text is refused", !pmix_hwloc_xml_ok("<a/>", 6));

    report("256 levels pass", nested_ok(256, false));
    report("256 levels pass, the last one self-closed", nested_ok(256, true));
    report("257 levels are refused", !nested_ok(257, false));
    report("257 levels are refused, the last one self-closed", !nested_ok(257, true));

    rc = unpack_nested_misc(254);
    report("a topology 256 levels deep unpacks", PMIX_SUCCESS == rc);
    rc = unpack_nested_misc(255);
    report("a topology 257 levels deep is refused", PMIX_ERR_BAD_PARAM == rc);
}

/* ------------------------------------------------------------------ */
/* printing a topology far wider than the render buffer                */
/* ------------------------------------------------------------------ */

/* The print handler renders each object's cpuset into a fixed stack buffer.
 * It used to declare that buffer half the size it then passed as the length
 * to hwloc_bitmap_snprintf, so a machine with enough PUs to need more than
 * the buffer's real size overran the stack. Build a synthetic topology whose
 * machine-level cpuset renders well past that boundary and confirm the render
 * is both complete and correct - a truncated (or corrupted) render is the
 * observable symptom short of an actual crash. */
static void test_topology_print_wide(void)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    hwloc_topology_t t = NULL;
    char *output = NULL;
    char *expected = NULL;
    int len;
    int ok = 0;

    if (0 != hwloc_topology_init(&t)) {
        report("wide topology prints its full cpuset (setup)", 0);
        return;
    }
    /* 4096 PUs -> a machine cpuset rendering to ~1400 characters */
    if (0 != hwloc_topology_set_synthetic(t, "pack:64 core:16 pu:4") ||
        0 != hwloc_topology_load(t)) {
        hwloc_topology_destroy(t);
        fprintf(stdout, "  SKIP: hwloc would not build the synthetic topology\n");
        return;
    }
    topo.source = strdup("hwloc");
    topo.topology = (void *) t;

    /* what a correct render of the root cpuset looks like */
    len = hwloc_bitmap_snprintf(NULL, 0, hwloc_get_root_obj(t)->cpuset);
    if (0 >= len) {
        goto cleanup;
    }
    expected = malloc((size_t) len + 1);
    if (NULL == expected) {
        goto cleanup;
    }
    hwloc_bitmap_snprintf(expected, (size_t) len + 1, hwloc_get_root_obj(t)->cpuset);
    if (1024 >= len) {
        fprintf(stdout, "  NOTE: synthetic cpuset is only %d chars - not past the old bound\n",
                len);
    }

    if (PMIX_SUCCESS != PMIx_Data_print(&output, NULL, &topo, PMIX_TOPO) || NULL == output) {
        fprintf(stdout, "    print of the wide topology failed\n");
        goto cleanup;
    }
    if (NULL != strstr(output, expected)) {
        ok = 1;
    } else {
        fprintf(stdout, "    %d-char cpuset was not rendered intact\n", len);
    }

cleanup:
    free(expected);
    free(output);
    PMIx_Topology_destruct(&topo);
    report("wide topology prints its full cpuset", ok);
}

/* ------------------------------------------------------------------ */
/* compute_distances argument screening                                */
/* ------------------------------------------------------------------ */

/* NOTE what is deliberately NOT tested here: a NULL topology or a NULL
 * cpuset. PMIx_Compute_distances(3) documents both as meaning "use the local
 * node's" / "use the caller's own location", so the library substitutes its
 * own and the call may well succeed. An earlier version of this file asserted
 * that a NULL topology was rejected; that contradicted the documented
 * contract and passed only where hwloc happens to discover no OS devices -
 * macOS, and inside a container. On a machine that reports a NIC it failed,
 * which is what a correct implementation should do.
 *
 * What IS invalid is an object that names a provider we are not, or one that
 * names no provider at all. Both are rejected before any device is examined,
 * so the outcome does not depend on what hardware the test happens to run
 * on. */
static void test_compute_distances_bad_params(void)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_device_distance_t *dist = NULL;
    size_t ndist = 0;
    pmix_cpuset_t cpuset;
    pmix_status_t rc;
    char path[2048];
    int ok;

#ifndef PMIX_TEST_TOPO_DIR
    return;
#else
    snprintf(path, sizeof(path), "%s/test-topo.xml", PMIX_TEST_TOPO_DIR);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stdout, "  SKIP: could not load %s\n", path);
        return;
    }
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0", &cpuset)) {
        report("compute_distances screens its arguments (setup)", 0);
        PMIx_Topology_destruct(&topo);
        return;
    }

    /* Whatever a cpuset or topology names as its source, it is hwloc's:
     * one that names none, or names something else, is measured exactly as
     * one that says "hwloc" - and is left naming what it named */
    {
        pmix_status_t rref;
        size_t nref;

        rref = PMIx_Compute_distances(&topo, &cpuset, NULL, 0, &dist, &ndist);
        nref = ndist;
        if (NULL != dist) {
            PMIX_DEVICE_DIST_FREE(dist, ndist);
        }
        report("compute_distances measures the fixture (reference)",
               PMIX_SUCCESS == rref && 0 < nref);

        free(cpuset.source);
        cpuset.source = NULL;
        dist = NULL;
        ndist = 0;
        rc = PMIx_Compute_distances(&topo, &cpuset, NULL, 0, &dist, &ndist);
        ok = (rref == rc && nref == ndist && NULL == cpuset.source);
        if (!ok) {
            fprintf(stdout, "    sourceless cpuset: rc=%s n=%d, with a source rc=%s n=%d\n",
                    PMIx_Error_string(rc), (int) ndist, PMIx_Error_string(rref), (int) nref);
        }
        report("compute_distances measures a cpuset with no source as hwloc's", ok);
        if (NULL != dist) {
            PMIX_DEVICE_DIST_FREE(dist, ndist);
        }

        cpuset.source = strdup("hwloc");
        free(topo.source);
        topo.source = strdup("someoneelse");
        dist = NULL;
        ndist = 0;
        rc = PMIx_Compute_distances(&topo, &cpuset, NULL, 0, &dist, &ndist);
        ok = (rref == rc && nref == ndist && 0 == strcmp("someoneelse", topo.source));
        if (!ok) {
            fprintf(stdout, "    other-source topology: rc=%s n=%d, with hwloc rc=%s n=%d\n",
                    PMIx_Error_string(rc), (int) ndist, PMIx_Error_string(rref), (int) nref);
        }
        report("compute_distances measures a topology naming another source as hwloc's", ok);
        if (NULL != dist) {
            PMIX_DEVICE_DIST_FREE(dist, ndist);
        }
        free(topo.source);
        topo.source = strdup("hwloc");
    }

    /* A structure that names us but carries no topology. The outer pointer
     * was screened and the inner one was not, so this went straight to
     * hwloc_topology_get_depth(NULL) - and PMIx_Compute_distances passes a
     * non-NULL topology through untouched, so the caller decides what is in
     * it. Every sibling in this file screens both. */
    {
        pmix_topology_t empty = PMIX_TOPOLOGY_STATIC_INIT;

        empty.source = strdup("hwloc");
        dist = NULL;
        ndist = 0;
        rc = PMIx_Compute_distances(&empty, &cpuset, NULL, 0, &dist, &ndist);
        ok = (PMIX_SUCCESS != rc);
        if (!ok) {
            fprintf(stdout, "    topology-less structure accepted: rc=%s\n",
                    PMIx_Error_string(rc));
        }
        report("compute_distances rejects a structure with no topology", ok);
        free(empty.source);
    }

    /* An empty info array is not a directive to widen the search: (ptr, 0)
     * and (NULL, 0) both mean "no directives", and the second already got
     * the default set of device types while the first got every type there
     * is - block and DMA devices included. Same fixture, so the two calls
     * are comparable. */
    {
        pmix_info_t empty_info;
        pmix_device_distance_t *d2 = NULL;
        size_t n2 = 0;
        pmix_status_t rc2;

        PMIX_INFO_CONSTRUCT(&empty_info);
        dist = NULL;
        ndist = 0;
        rc = PMIx_Compute_distances(&topo, &cpuset, NULL, 0, &dist, &ndist);
        rc2 = PMIx_Compute_distances(&topo, &cpuset, &empty_info, 0, &d2, &n2);
        ok = (rc == rc2 && ndist == n2);
        if (!ok) {
            fprintf(stdout, "    (NULL,0) gave rc=%s n=%d, (ptr,0) gave rc=%s n=%d\n",
                    PMIx_Error_string(rc), (int) ndist,
                    PMIx_Error_string(rc2), (int) n2);
        }
        report("compute_distances reads (ptr,0) as no directives", ok);
        if (NULL != dist) {
            PMIX_DEVICE_DIST_FREE(dist, ndist);
        }
        if (NULL != d2) {
            PMIX_DEVICE_DIST_FREE(d2, n2);
        }
        PMIX_INFO_DESTRUCT(&empty_info);
    }

    PMIX_CPUSET_DESTRUCT(&cpuset);
    PMIx_Topology_destruct(&topo);
#endif
}

/* pmix_device_distance_t(5) says mindist and maxdist exist "to support cases
 * where the process may be bound to more than one location, and those
 * locations are at different distances from the device". The implementation
 * could not produce that: it took the common ancestor between the device and
 * the single lowest object covering the WHOLE cpuset, inside a loop over the
 * PUs - so the value did not vary with the loop index and every device on
 * every machine came back with mindist == maxdist.
 *
 * Drive it from a fixture that has both several packages and real network
 * devices, and derive the cpusets from the topology rather than writing bit
 * lists by hand. Two properties are asserted: one location yields one
 * distance, and a multi-location binding whose locations really do sit at
 * different distances yields a range. */
static void test_compute_distances_range(void)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    hwloc_topology_t t = NULL;
    hwloc_obj_t pkg;
    pmix_cpuset_t wide, single;
    pmix_device_distance_t *dist = NULL;
    size_t ndist = 0, n;
    char path[2048], *list = NULL, spec[4096];
    int invariant_ok = 0, range_ok = 0, single_ok = 0;

#ifndef PMIX_TEST_TOPO_DIR
    return;
#else
    PMIX_CPUSET_CONSTRUCT(&wide);
    PMIX_CPUSET_CONSTRUCT(&single);

    snprintf(path, sizeof(path), "%s/test-topo.xml", PMIX_TEST_TOPO_DIR);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stdout, "  SKIP: could not load %s\n", path);
        return;
    }
    t = (hwloc_topology_t) topo.topology;

    /* one whole package: several locations, and on this fixture they sit at
     * different depths of common ancestry with the NICs */
    pkg = hwloc_get_obj_by_type(t, HWLOC_OBJ_PACKAGE, 0);
    if (NULL == pkg || NULL == pkg->cpuset || 0 > hwloc_bitmap_list_asprintf(&list, pkg->cpuset)) {
        fprintf(stdout, "  SKIP: fixture has no package cpuset\n");
        goto cleanup;
    }
    snprintf(spec, sizeof(spec), "hwloc:%s", list);
    free(list);
    list = NULL;
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string(spec, &wide)) {
        fprintf(stdout, "  SKIP: could not parse the package cpuset\n");
        goto cleanup;
    }

    if (PMIX_SUCCESS != PMIx_Compute_distances(&topo, &wide, NULL, 0, &dist, &ndist) ||
        0 == ndist) {
        fprintf(stdout, "  SKIP: fixture reported no devices for package 0\n");
        goto cleanup;
    }

    invariant_ok = 1;
    for (n = 0; n < ndist; n++) {
        if (dist[n].mindist > dist[n].maxdist) {
            fprintf(stdout, "    %s: mindist %u > maxdist %u\n", dist[n].osname,
                    dist[n].mindist, dist[n].maxdist);
            invariant_ok = 0;
        }
        if (dist[n].mindist < dist[n].maxdist) {
            range_ok = 1;
        }
    }
    report("device distances never report mindist > maxdist", invariant_ok);
    if (!range_ok) {
        fprintf(stdout, "    no device reported a range across the %u PUs of package 0;\n"
                        "    every location measured the same distance\n",
                hwloc_bitmap_weight(pkg->cpuset));
    }
    report("a multi-location binding yields a distance range", range_ok);
    PMIX_DEVICE_DIST_FREE(dist, ndist);
    dist = NULL;
    ndist = 0;

    /* and the converse: bound to exactly one PU, there is one distance */
    if (0 > hwloc_bitmap_list_asprintf(&list, hwloc_get_obj_by_type(t, HWLOC_OBJ_PU, 0)->cpuset)) {
        goto cleanup;
    }
    snprintf(spec, sizeof(spec), "hwloc:%s", list);
    free(list);
    list = NULL;
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string(spec, &single) ||
        PMIX_SUCCESS != PMIx_Compute_distances(&topo, &single, NULL, 0, &dist, &ndist) ||
        0 == ndist) {
        fprintf(stdout, "  SKIP: no devices for a single-PU cpuset\n");
        goto cleanup;
    }
    single_ok = 1;
    for (n = 0; n < ndist; n++) {
        if (dist[n].mindist != dist[n].maxdist) {
            fprintf(stdout, "    %s: single location gave min=%u max=%u\n", dist[n].osname,
                    dist[n].mindist, dist[n].maxdist);
            single_ok = 0;
        }
    }
    report("a single-location binding yields a single distance", single_ok);

cleanup:
    if (NULL != dist) {
        PMIX_DEVICE_DIST_FREE(dist, ndist);
    }
    free(list);
    PMIX_CPUSET_DESTRUCT(&wide);
    PMIX_CPUSET_DESTRUCT(&single);
    PMIx_Topology_destruct(&topo);
#endif
}

/* Measuring from a device goes through the public entry point with no
 * cpuset at all - which the client used to take as "go and find mine", and
 * then measure from wherever that was.  Drive it with the GPU on the
 * second root complex of test/topologies/multi-rc.xml: the only right
 * answer is the two NICs behind that GPU's own switch. */
static void test_compute_distances_from_device(void)
{
#ifdef PMIX_TEST_TOPO_DIR
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_device_distance_t *dist = NULL;
    pmix_device_type_t type = PMIX_DEVTYPE_OPENFABRICS;
    pmix_info_t info[2];
    size_t ndist = 0, n;
    uint16_t nearest = UINT16_MAX;
    char path[2048];
    int good = 0, count = 0;
    pmix_status_t rc;

    snprintf(path, sizeof(path), "%s/multi-rc.xml", PMIX_TEST_TOPO_DIR);
    if (0 != load_topo_file(path, &topo)) {
        report("compute_distances from a device (could not load fixture)", 0);
        return;
    }
    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_DIST_ORIGIN, "cuda1", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_TYPE, &type, PMIX_DEVTYPE);
    rc = PMIx_Compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    if (PMIX_SUCCESS == rc) {
        for (n = 0; n < ndist; n++) {
            if (dist[n].mindist < nearest) {
                nearest = dist[n].mindist;
            }
        }
        good = 1;
        for (n = 0; n < ndist; n++) {
            if (dist[n].mindist != nearest) {
                continue;
            }
            ++count;
            if (0 != strcmp(dist[n].osname, "rdmap32s0")
                && 0 != strcmp(dist[n].osname, "rdmap33s0")) {
                fprintf(stdout, "    %s is nearest to cuda1\n", dist[n].osname);
                good = 0;
            }
        }
        good = good && (2 == count);
        PMIx_Device_distance_free(dist, ndist);
    } else {
        fprintf(stdout, "    PMIx_Compute_distances: %s\n", PMIx_Error_string(rc));
    }
    report("compute_distances from a device needs no cpuset", good);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIx_Topology_destruct(&topo);
#endif
}

/* ------------------------------------------------------------------ */
/* relative locality                                                   */
/* ------------------------------------------------------------------ */

static void test_relative_locality(void)
{
    pmix_locality_t loc;
    pmix_status_t rc;
    int ok = 0;

    /* same NUMA/package/core, different hardware thread */
    rc = PMIx_Get_relative_locality("hwloc:NM0:SK0:CR0:HT0",
                                    "hwloc:NM0:SK0:CR0:HT1", &loc);
    if (PMIX_SUCCESS != rc) {
        fprintf(stdout, "    get_relative_locality failed: %s\n", PMIx_Error_string(rc));
        goto step2;
    }
    if ((loc & PMIX_LOCALITY_SHARE_NUMA) && (loc & PMIX_LOCALITY_SHARE_PACKAGE) &&
        (loc & PMIX_LOCALITY_SHARE_CORE) && !(loc & PMIX_LOCALITY_SHARE_HWTHREAD)) {
        ok = 1;
    } else {
        fprintf(stdout, "    unexpected locality bits: 0x%x\n", (unsigned) loc);
    }
    report("relative locality: shared core, distinct hwthread", ok);

step2:
    /* identical locality strings share everything down to the hwthread */
    ok = 0;
    rc = PMIx_Get_relative_locality("hwloc:NM0:SK0:CR0:HT3",
                                    "hwloc:NM0:SK0:CR0:HT3", &loc);
    if (PMIX_SUCCESS == rc &&
        (loc & PMIX_LOCALITY_SHARE_CORE) && (loc & PMIX_LOCALITY_SHARE_HWTHREAD)) {
        ok = 1;
    } else {
        fprintf(stdout, "    identical locality did not share hwthread: rc=%s bits=0x%x\n",
                PMIx_Error_string(rc), (unsigned) loc);
    }
    report("relative locality: identical strings share hwthread", ok);

    /* The bare, unprefixed form -- which is what
     * PMIx_server_generate_locality_string actually emits and what a host
     * environment stores as PMIX_LOCALITY_STRING. The literals above all
     * carry an "hwloc:" prefix, which is exactly why this gap survived: the
     * consumer demanded a prefix the producer never wrote, so the usage
     * documented for PMIx_Get_relative_locality returned
     * PMIX_ERR_TAKE_NEXT_OPTION and no locality at all. */
    ok = 0;
    rc = PMIx_Get_relative_locality("NM0:SK0:CR0:HT0", "NM0:SK0:CR0:HT1", &loc);
    if (PMIX_SUCCESS == rc &&
        (loc & PMIX_LOCALITY_SHARE_NUMA) && (loc & PMIX_LOCALITY_SHARE_PACKAGE) &&
        (loc & PMIX_LOCALITY_SHARE_CORE) && !(loc & PMIX_LOCALITY_SHARE_HWTHREAD)) {
        ok = 1;
    } else {
        fprintf(stdout, "    unprefixed locality rejected: rc=%s bits=0x%x\n",
                PMIx_Error_string(rc), (unsigned) loc);
    }
    report("relative locality: unprefixed strings are accepted", ok);

    /* both spellings must yield the same answer */
    ok = 0;
    {
        pmix_locality_t bare = 0, pref = 0;
        pmix_status_t rc1, rc2;
        rc1 = PMIx_Get_relative_locality("SK0:L20:L10:CR1:HT1:NM0",
                                         "SK0:L20:L10:CR0:HT0:NM0", &bare);
        rc2 = PMIx_Get_relative_locality("hwloc:SK0:L20:L10:CR1:HT1:NM0",
                                         "hwloc:SK0:L20:L10:CR0:HT0:NM0", &pref);
        if (PMIX_SUCCESS == rc1 && PMIX_SUCCESS == rc2 && bare == pref && 0 != bare) {
            ok = 1;
        } else {
            fprintf(stdout, "    bare=0x%x (%s) vs prefixed=0x%x (%s)\n",
                    (unsigned) bare, PMIx_Error_string(rc1),
                    (unsigned) pref, PMIx_Error_string(rc2));
        }
    }
    report("relative locality: bare and prefixed agree", ok);

    /* a string belonging to some other provider must still be passed along,
     * not misparsed as one of ours */
    ok = 0;
    rc = PMIx_Get_relative_locality("someoneelse:NM0:SK0",
                                    "someoneelse:NM0:SK0", &loc);
    if (PMIX_ERR_TAKE_NEXT_OPTION == rc) {
        ok = 1;
    } else {
        fprintf(stdout, "    foreign locality was not passed on: rc=%s\n",
                PMIx_Error_string(rc));
    }
    report("relative locality: a foreign provider's string is passed on", ok);

    /* and a NULL must be reported rather than dereferenced */
    ok = 0;
    rc = PMIx_Get_relative_locality(NULL, "NM0:SK0", &loc);
    if (PMIX_SUCCESS != rc) {
        ok = 1;
    }
    report("relative locality: NULL input is rejected, not dereferenced", ok);

    /* A locality string is text: it reaches here either from a host
     * environment's PMIX_LOCALITY_STRING or straight from the caller of
     * PMIx_Get_relative_locality, and only its FIRST token is ever vouched
     * for (locality_payload claims a bare string on its leading type code,
     * a prefixed one on the prefix). Everything after that used to be
     * trusted to be a two-letter code followed by a bitmap.
     *
     * Two shapes broke it, and neither is exotic:
     *
     *   - a payload with no tokens at all. PMIx_Argv_split drops empty
     *     fields, so "hwloc:" and "hwloc:::" split to NOTHING and it hands
     *     back a NULL array rather than an empty one - and the walk read
     *     set1[0] without checking.
     *   - a token shorter than the two-letter code. The bitmap is read from
     *     offset 2, so a one-character token was read past the end of its
     *     own allocation.
     *
     * Neither may crash, and neither may claim a shared resource it did not
     * find: the answer for two processes with nothing in common is that
     * they share the node. */
    {
        struct {
            const char *l1;
            const char *l2;
            const char *what;
        } cases[] = {
            {"hwloc:", "hwloc:", "an empty payload"},
            {"hwloc:::", "hwloc:::", "a payload that is all separators"},
            {"hwloc:", "SK0:CR0", "an empty payload against a real one"},
            {"SK0:X", "SK0:X", "a token shorter than its type code"},
            {"SK0:X:CR0", "SK0:X:CR0", "a short token between real ones"},
        };
        size_t c;

        for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            loc = 0;
            rc = PMIx_Get_relative_locality(cases[c].l1, cases[c].l2, &loc);
            ok = (PMIX_ERR_TAKE_NEXT_OPTION == rc)
                 || (PMIX_SUCCESS == rc && PMIX_LOCALITY_SHARE_NODE == loc)
                 || (PMIX_ERR_BAD_PARAM == rc);
            if (!ok) {
                fprintf(stdout, "    %s: rc=%s loc=0x%x\n", cases[c].what,
                        PMIx_Error_string(rc), (unsigned) loc);
            }
            report(cases[c].what, ok);
        }
        /* the short token must not have swallowed the real ones around it */
        loc = 0;
        rc = PMIx_Get_relative_locality("SK0:X:CR0", "SK0:X:CR0", &loc);
        ok = (PMIX_SUCCESS != rc)
             || (0 != (loc & PMIX_LOCALITY_SHARE_PACKAGE)
                 && 0 != (loc & PMIX_LOCALITY_SHARE_CORE));
        report("relative locality: real tokens survive a malformed neighbor", ok);
    }
}

/* ------------------------------------------------------------------ */
/* malformed cpusets handed to the string generators                   */
/* ------------------------------------------------------------------ */

/* A cpuset carries a "source" naming the provider that produced its
 * bitmap, and hwloc is the only provider there is: whatever the source
 * says - nothing at all, or another name - the generators read the
 * bitmap as hwloc's, give what they give for "hwloc", and leave the
 * caller's source alone. Both once read a NULL source with strncasecmp
 * and crashed. The one thing they must not read as a bitmap is the
 * library's flat form, whose "bitmap" is a string. */
static void test_cpuset_string_bad_source(void)
{
    pmix_cpuset_t cpuset;
    pmix_status_t rc, rloc;
    char *str, *refstr = NULL, *refloc = NULL;
    const char *names[] = {NULL, "someoneelse"};
    int ok;

    /* what "hwloc" gives */
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &cpuset) ||
        PMIX_SUCCESS != PMIx_server_generate_cpuset_string(&cpuset, &refstr)) {
        report("cpuset generators read any source as hwloc's (setup)", 0);
        PMIX_CPUSET_DESTRUCT(&cpuset);
        return;
    }
    rloc = PMIx_server_generate_locality_string(&cpuset, &refloc);
    report("generate_locality_string answers for \"hwloc\" (reference)",
           PMIX_SUCCESS == rloc && NULL != refloc);

    for (size_t k = 0; k < 2; k++) {
        free(cpuset.source);
        cpuset.source = (NULL == names[k]) ? NULL : strdup(names[k]);

        str = (char *) 0x1;
        rc = PMIx_server_generate_cpuset_string(&cpuset, &str);
        ok = (PMIX_SUCCESS == rc && NULL != str && 0 == strcmp(refstr, str));
        if (!ok) {
            fprintf(stdout, "    generate_cpuset_string(%s): rc=%s\n",
                    (NULL == names[k]) ? "NULL" : names[k], PMIx_Error_string(rc));
        }
        report((0 == k) ? "generate_cpuset_string reads a NULL source as hwloc's"
                        : "generate_cpuset_string reads another source as hwloc's", ok);
        if (PMIX_SUCCESS == rc) {
            free(str);
        }

        str = (char *) 0x1;
        rc = PMIx_server_generate_locality_string(&cpuset, &str);
        ok = (rloc == rc &&
              ((NULL == refloc && NULL == str) ||
               (NULL != refloc && NULL != str && 0 == strcmp(refloc, str))));
        if (!ok) {
            fprintf(stdout, "    generate_locality_string(%s): rc=%s, hwloc gave %s\n",
                    (NULL == names[k]) ? "NULL" : names[k], PMIx_Error_string(rc),
                    PMIx_Error_string(rloc));
        }
        report((0 == k) ? "generate_locality_string reads a NULL source as hwloc's"
                        : "generate_locality_string reads another source as hwloc's", ok);
        if (PMIX_SUCCESS == rc && (char *) 0x1 != str) {
            free(str);
        }
        ok = (NULL == names[k]) ? (NULL == cpuset.source)
                                : (NULL != cpuset.source && 0 == strcmp(names[k], cpuset.source));
        report((0 == k) ? "the generators leave a NULL source NULL"
                        : "the generators leave another source as it was", ok);
    }
    free(refstr);
    free(refloc);
    PMIX_CPUSET_DESTRUCT(&cpuset);

    /* a process that is not bound: no set to render, and no error */
    PMIX_CPUSET_CONSTRUCT(&cpuset);
    cpuset.source = strdup("hwloc");
    str = (char *) 0x1;
    rc = PMIx_server_generate_cpuset_string(&cpuset, &str);
    ok = (PMIX_SUCCESS == rc && NULL == str);
    if (!ok) {
        fprintf(stdout, "    unbound cpuset: rc=%s\n", PMIx_Error_string(rc));
    }
    report("generate_cpuset_string answers an unbound cpuset with no string", ok);
    str = (char *) 0x1;
    rc = PMIx_server_generate_locality_string(&cpuset, &str);
    report("generate_locality_string answers an unbound cpuset with no string",
           PMIX_SUCCESS == rc && NULL == str);
    PMIX_CPUSET_DESTRUCT(&cpuset);

    /* a NULL cpuset pointer */
    str = (char *) 0x1;
    rc = PMIx_server_generate_cpuset_string(NULL, &str);
    ok = (PMIX_SUCCESS != rc && NULL == str);
    report("generate_cpuset_string rejects a NULL cpuset", ok);

    str = (char *) 0x1;
    rc = PMIx_server_generate_locality_string(NULL, &str);
    ok = (PMIX_SUCCESS != rc && NULL == str);
    report("generate_locality_string rejects a NULL cpuset", ok);

    /* the flat form: its bitmap is a list string, not an hwloc bitmap */
    {
        pmix_cpuset_t flat;

        flat.source = (char *) PMIX_HWLOC_FLAT_SOURCE;
        flat.bitmap = (void *) "0-3";
        str = (char *) 0x1;
        rc = PMIx_server_generate_cpuset_string(&flat, &str);
        ok = (PMIX_SUCCESS != rc && NULL == str);
        report("generate_cpuset_string does not read the flat form as a bitmap", ok);

        str = (char *) 0x1;
        rc = PMIx_server_generate_locality_string(&flat, &str);
        ok = (PMIX_SUCCESS != rc && NULL == str);
        report("generate_locality_string does not read the flat form as a bitmap", ok);
    }
}

/* The producer/consumer pair, driven end to end with no literals in the
 * middle. The unit test missed the prefix mismatch between
 * PMIx_server_generate_locality_string and PMIx_Get_relative_locality for
 * years precisely because it hand-wrote "hwloc:NM0:..." strings that matched
 * what the consumer wanted rather than what the producer emits. Build the
 * cpusets here, run them through the real generator, and hand the generator's
 * own output to the consumer. */
static void test_locality_generator_to_consumer(void)
{
    pmix_cpuset_t c1, c2;
    char *loc1 = NULL, *loc2 = NULL;
    pmix_locality_t bits = 0;
    pmix_status_t rc;
    int ok = 0;

    PMIX_CPUSET_CONSTRUCT(&c1);
    PMIX_CPUSET_CONSTRUCT(&c2);

    /* two single-PU cpusets on this machine's own topology */
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0", &c1) ||
        PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0", &c2)) {
        report("generator output is accepted by get_relative_locality (setup)", 0);
        goto cleanup;
    }

    rc = PMIx_server_generate_locality_string(&c1, &loc1);
    if (PMIX_SUCCESS == rc) {
        rc = PMIx_server_generate_locality_string(&c2, &loc2);
    }
    if (PMIX_SUCCESS != rc || NULL == loc1 || NULL == loc2) {
        /* A machine can legitimately have no locality to report for cpu 0 -
         * an unbound single-PU container, for one. That is a SKIP, and it
         * must leave through a path that does not call report(): falling into
         * the cleanup label below would have counted it as a failure. */
        fprintf(stdout, "  SKIP: no locality for cpu 0 on this machine (rc=%s)\n",
                PMIx_Error_string(rc));
        free(loc1);
        free(loc2);
        PMIX_CPUSET_DESTRUCT(&c1);
        PMIX_CPUSET_DESTRUCT(&c2);
        return;
    }

    /* the generator writes a bare, unprefixed token list - if that ever
     * changes, the assertion below is the thing that should be revisited,
     * not quietly relaxed */
    if (0 == strncasecmp(loc1, "hwloc:", 6)) {
        fprintf(stdout, "  NOTE: generator now emits a prefixed string (%s)\n", loc1);
    }

    rc = PMIx_Get_relative_locality(loc1, loc2, &bits);
    if (PMIX_SUCCESS == rc && (bits & PMIX_LOCALITY_SHARE_NODE) &&
        (bits & PMIX_LOCALITY_SHARE_HWTHREAD)) {
        ok = 1;
    } else {
        fprintf(stdout, "    generator output '%s' rejected/misread: rc=%s bits=0x%x\n",
                loc1, PMIx_Error_string(rc), (unsigned) bits);
    }

cleanup:
    free(loc1);
    free(loc2);
    PMIX_CPUSET_DESTRUCT(&c1);
    PMIX_CPUSET_DESTRUCT(&c2);
    report("generator output is accepted by get_relative_locality", ok);
}

/* ------------------------------------------------------------------ */

/* Run the full topology datatype battery against one topology. */
static void run_topology_suite(pmix_topology_t *topo, const char *label, int this_system)
{
    test_topology_pack_unpack(topo, label);
    test_topology_pack_unpack_multiple(topo, label);
    test_topology_get_size(topo, label);
    if (this_system) {
        test_topology_print_local(topo);
    } else {
        test_topology_print_imported(topo, label);
    }
}

/* An EMPTY pmix_topology_t is a value, not a broken object.
 *
 * A caller with no topology of its own says so by handing over a zeroed
 * pmix_topology_t - they cannot pass a NULL pointer, because the generic
 * pack entry point rejects a NULL source before any type handler is
 * reached. pmix_hwloc_pack_topology() is written around that and says so in
 * its comment; the copy and print handlers beside it were not, and both
 * dereference the inner pointer through hwloc (hwloc_topology_dup() reads
 * its source's root object before it validates anything, and
 * hwloc_get_root_obj() does not check its argument at all).
 *
 * Drive it through the public value API rather than the handlers directly,
 * because that is how a caller reaches them. */
static void test_empty_topology_value(void)
{
    pmix_topology_t empty = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_value_t src, dst;
    pmix_status_t rc;
    char *str = NULL;
    int ok;

    empty.source = strdup("hwloc");

    PMIX_VALUE_CONSTRUCT(&src);
    PMIX_VALUE_CONSTRUCT(&dst);
    src.type = PMIX_TOPO;
    src.data.topo = &empty;

    /* copy */
    rc = PMIx_Value_xfer(&dst, &src);
    ok = (PMIX_SUCCESS == rc && NULL != dst.data.topo
          && NULL == dst.data.topo->topology);
    if (!ok) {
        fprintf(stdout, "    empty topology copy: rc=%s\n", PMIx_Error_string(rc));
    }
    report("an empty topology value can be copied", ok);
    if (PMIX_SUCCESS == rc) {
        PMIX_VALUE_DESTRUCT(&dst);
    }

    /* print - "no tree to render" is an answer, a crash is not */
    str = PMIx_Value_string(&src);
    report("an empty topology value can be handed to the printer", 1);
    if (NULL != str) {
        free(str);
    }

    free(empty.source);
}

/* Comparing two PMIX_TOPO values.
 *
 * cmp_topo() stringifies both topologies and compares the strings, and it
 * used to hand the renderer t->topology - the inner hwloc handle - where a
 * pmix_topology_t * is wanted. That member is a void *, so it converted
 * silently, and the renderer read its own "source" field out of the head of
 * struct hwloc_topology: a pointer assembled from whatever integers sit
 * there, handed straight to strncasecmp. Comparing a topology to itself is
 * enough to reach it. */
static void test_topology_value_compare(void)
{
    pmix_topology_t real = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_value_t v1, v2;
    pmix_value_cmp_t cmp;
    pmix_status_t rc;

    rc = PMIx_Load_topology(&real);
    if (PMIX_SUCCESS != rc || NULL == real.topology) {
        fprintf(stdout, "  SKIP: no local topology to compare\n");
        return;
    }
    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_TOPO;
    v1.data.topo = &real;
    v2.type = PMIX_TOPO;
    v2.data.topo = &real;
    cmp = PMIx_Value_compare(&v1, &v2);
    if (PMIX_EQUAL != cmp) {
        fprintf(stdout, "    a topology did not compare equal to itself: %d\n",
                (int) cmp);
    }
    report("a topology value compares equal to itself", PMIX_EQUAL == cmp);
}

/* The same shape, one type over: cmp_cpuset() handed the renderer
 * cs->bitmap - the inner hwloc_bitmap_t - where the pmix_cpuset_t is
 * wanted, and read its "source" out of the head of struct hwloc_bitmap_s. */
static void test_cpuset_value_compare(void)
{
    pmix_cpuset_t cpuset;
    pmix_value_t v1, v2;
    pmix_value_cmp_t cmp;

    PMIX_CPUSET_CONSTRUCT(&cpuset);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &cpuset)) {
        report("cpuset compare (setup)", 0);
        return;
    }
    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_PROC_CPUSET;
    v1.data.cpuset = &cpuset;
    v2.type = PMIX_PROC_CPUSET;
    v2.data.cpuset = &cpuset;
    cmp = PMIx_Value_compare(&v1, &v2);
    if (PMIX_EQUAL != cmp) {
        fprintf(stdout, "    a cpuset did not compare equal to itself: %d\n",
                (int) cmp);
    }
    report("a cpuset value compares equal to itself", PMIX_EQUAL == cmp);
    PMIX_CPUSET_DESTRUCT(&cpuset);
}

/* Two arrays of cpusets, or of topologies, that differ must not compare
 * equal: the array arms of the compare must read both arrays. */
static void test_hwloc_array_compare(pmix_topology_t *topo)
{
    pmix_data_array_t *d1, *d2;
    pmix_value_t v1, v2;
    pmix_value_cmp_t cmp;
    pmix_cpuset_t *cs;
    pmix_topology_t *tp;

    d1 = PMIx_Data_array_create(1, PMIX_PROC_CPUSET);
    d2 = PMIx_Data_array_create(1, PMIX_PROC_CPUSET);
    cs = (pmix_cpuset_t *) d1->array;
    PMIx_Parse_cpuset_string("hwloc:0-3", &cs[0]);
    cs = (pmix_cpuset_t *) d2->array;
    PMIx_Parse_cpuset_string("hwloc:4-7", &cs[0]);
    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_DATA_ARRAY;
    v1.data.darray = d1;
    v2.type = PMIX_DATA_ARRAY;
    v2.data.darray = d2;
    cmp = PMIx_Value_compare(&v1, &v2);
    report("arrays of different cpusets do not compare equal", PMIX_EQUAL != cmp);
    PMIX_VALUE_DESTRUCT(&v1);
    PMIX_VALUE_DESTRUCT(&v2);

    /* a topology against the empty one */
    d1 = PMIx_Data_array_create(1, PMIX_TOPO);
    d2 = PMIx_Data_array_create(1, PMIX_TOPO);
    tp = (pmix_topology_t *) d1->array;
    if (PMIX_SUCCESS != pmix_hwloc_copy_topology(&tp[0], topo)) {
        report("arrays of different topologies (setup)", 0);
        PMIx_Data_array_free(d1);
        PMIx_Data_array_free(d2);
        return;
    }
    tp = (pmix_topology_t *) d2->array;
    tp[0].source = strdup("hwloc");
    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_DATA_ARRAY;
    v1.data.darray = d1;
    v2.type = PMIX_DATA_ARRAY;
    v2.data.darray = d2;
    cmp = PMIx_Value_compare(&v1, &v2);
    report("arrays of different topologies do not compare equal", PMIX_EQUAL != cmp);
    PMIX_VALUE_DESTRUCT(&v1);
    PMIX_VALUE_DESTRUCT(&v2);
}

/* Only the "hwloc" prefix of a source has to match. PMIx_Load_topology
 * names hwloc's version in its source ("hwloc:2.12.2"), and every copy
 * says just "hwloc", so a strict compare counted a topology and its own
 * copy as different objects. */
static void test_source_prefix_compare(pmix_topology_t *topo)
{
    pmix_topology_t *copy = NULL;
    pmix_cpuset_t a, b;
    pmix_value_t v1, v2;
    pmix_value_cmp_t cmp;
    pmix_status_t rc;

    rc = PMIx_Data_copy((void **) &copy, topo, PMIX_TOPO);
    if (PMIX_SUCCESS != rc || NULL == copy) {
        report("a topology equals its copy (setup)", 0);
        return;
    }
    if (0 == strcmp(topo->source, copy->source)) {
        fprintf(stdout, "    the loaded topology and its copy share a source (\"%s\")\n",
                topo->source);
    }
    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_TOPO;
    v1.data.topo = topo;
    v2.type = PMIX_TOPO;
    v2.data.topo = copy;
    cmp = PMIx_Value_compare(&v1, &v2);
    if (PMIX_EQUAL != cmp) {
        fprintf(stdout, "    \"%s\" vs \"%s\": %d\n", topo->source, copy->source, (int) cmp);
    }
    report("a loaded topology compares equal to its copy", PMIX_EQUAL == cmp);
    PMIx_Topology_free(copy, 1);

    PMIX_CPUSET_CONSTRUCT(&a);
    PMIX_CPUSET_CONSTRUCT(&b);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &a) ||
        PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &b)) {
        report("cpuset source prefix compare (setup)", 0);
        PMIX_CPUSET_DESTRUCT(&a);
        PMIX_CPUSET_DESTRUCT(&b);
        return;
    }
    free(a.source);
    a.source = strdup("hwloc:2.12.2");
    v1.type = PMIX_PROC_CPUSET;
    v1.data.cpuset = &a;
    v2.type = PMIX_PROC_CPUSET;
    v2.data.cpuset = &b;
    cmp = PMIx_Value_compare(&v1, &v2);
    report("cpusets whose sources differ after \"hwloc\" compare equal", PMIX_EQUAL == cmp);

    free(a.source);
    a.source = strdup("other");
    cmp = PMIx_Value_compare(&v1, &v2);
    report("a cpuset naming another source is hwloc's, and compares equal",
           PMIX_EQUAL == cmp);
    PMIX_CPUSET_DESTRUCT(&a);
    PMIX_CPUSET_DESTRUCT(&b);
}

/* An unbound process has a cpuset with no bitmap. Pack and unpack carry
 * one, and so must the heap copy: PMIx_Data_copy used to refuse it, and
 * PMIx_Value_xfer then reported success with the destination never
 * written. Two unbound cpusets are the same cpuset, and neither equals a
 * bound one. */
static void test_unbound_cpuset(void)
{
    pmix_cpuset_t unbound, other, bound;
    pmix_cpuset_t *copy = NULL;
    pmix_value_t v1, v2;
    pmix_value_cmp_t cmp;
    pmix_status_t rc;
    int ok;

    PMIX_CPUSET_CONSTRUCT(&unbound);
    unbound.source = strdup("hwloc");
    PMIX_CPUSET_CONSTRUCT(&other);
    other.source = strdup("hwloc");
    PMIX_CPUSET_CONSTRUCT(&bound);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &bound)) {
        report("unbound cpuset (setup)", 0);
        goto out;
    }

    rc = PMIx_Data_copy((void **) &copy, &unbound, PMIX_PROC_CPUSET);
    ok = (PMIX_SUCCESS == rc && NULL != copy && NULL != copy->source &&
          0 == strcmp(copy->source, "hwloc") && NULL == copy->bitmap);
    if (!ok) {
        fprintf(stdout, "    PMIx_Data_copy: %s\n", PMIx_Error_string(rc));
    }
    report("PMIx_Data_copy copies an unbound cpuset", ok);
    if (NULL != copy) {
        PMIx_Cpuset_free(copy, 1);
    }

    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_PROC_CPUSET;
    v1.data.cpuset = &unbound;
    rc = PMIx_Value_xfer(&v2, &v1);
    ok = (PMIX_SUCCESS == rc && PMIX_PROC_CPUSET == v2.type && NULL != v2.data.cpuset &&
          NULL != v2.data.cpuset->source && NULL == v2.data.cpuset->bitmap);
    if (!ok) {
        fprintf(stdout, "    PMIx_Value_xfer: %s\n", PMIx_Error_string(rc));
    }
    report("PMIx_Value_xfer copies an unbound cpuset", ok);
    if (PMIX_SUCCESS == rc) {
        PMIX_VALUE_DESTRUCT(&v2);
    }

    v2.type = PMIX_PROC_CPUSET;
    v2.data.cpuset = &other;
    cmp = PMIx_Value_compare(&v1, &v2);
    report("two unbound cpusets compare equal", PMIX_EQUAL == cmp);
    v2.data.cpuset = &bound;
    cmp = PMIx_Value_compare(&v1, &v2);
    report("an unbound cpuset does not equal a bound one", PMIX_EQUAL != cmp);

out:
    PMIX_CPUSET_DESTRUCT(&unbound);
    PMIX_CPUSET_DESTRUCT(&other);
    PMIX_CPUSET_DESTRUCT(&bound);
}

/* A cpuset or topology that names no source is hwloc's. The heap copy
 * used to refuse one, and PMIx_Value_xfer then handed back the caller's
 * own object as the copy - so the two values freed one struct between
 * them. Both copies must now be real ones, labeled hwloc's, and such a
 * cpuset compares equal to the same set with a source. */
static void test_unsourced(pmix_topology_t *topo)
{
    pmix_cpuset_t cs, named, *ccopy = NULL;
    pmix_topology_t bare, *tcopy = NULL;
    pmix_value_t v1, v2;
    pmix_status_t rc;
    int ok;

    PMIX_CPUSET_CONSTRUCT(&cs);
    PMIX_CPUSET_CONSTRUCT(&named);
    if (PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &cs) ||
        PMIX_SUCCESS != PMIx_Parse_cpuset_string("hwloc:0-3", &named)) {
        report("a cpuset with no source (setup)", 0);
        goto out;
    }
    free(cs.source);
    cs.source = NULL;

    rc = PMIx_Data_copy((void **) &ccopy, &cs, PMIX_PROC_CPUSET);
    ok = (PMIX_SUCCESS == rc && NULL != ccopy && NULL != ccopy->source &&
          0 == strcmp("hwloc", ccopy->source) && NULL != ccopy->bitmap &&
          ccopy->bitmap != cs.bitmap &&
          hwloc_bitmap_isequal((hwloc_bitmap_t) cs.bitmap, (hwloc_bitmap_t) ccopy->bitmap));
    report("PMIx_Data_copy copies a cpuset with no source", ok);
    if (NULL != ccopy) {
        PMIx_Cpuset_free(ccopy, 1);
    }

    PMIX_VALUE_CONSTRUCT(&v1);
    PMIX_VALUE_CONSTRUCT(&v2);
    v1.type = PMIX_PROC_CPUSET;
    v1.data.cpuset = &cs;
    rc = PMIx_Value_xfer(&v2, &v1);
    ok = (PMIX_SUCCESS == rc && NULL != v2.data.cpuset && &cs != v2.data.cpuset &&
          NULL != v2.data.cpuset->bitmap && cs.bitmap != v2.data.cpuset->bitmap);
    report("PMIx_Value_xfer copies a cpuset with no source rather than sharing it", ok);
    if (PMIX_SUCCESS == rc && &cs != v2.data.cpuset) {
        PMIX_VALUE_DESTRUCT(&v2);
    }

    v2.type = PMIX_PROC_CPUSET;
    v2.data.cpuset = &named;
    report("a cpuset with no source equals the same set from hwloc",
           PMIX_EQUAL == PMIx_Value_compare(&v1, &v2));

    /* and one that names another source: copied as hwloc's */
    free(cs.source);
    cs.source = strdup("other");
    ccopy = NULL;
    rc = PMIx_Data_copy((void **) &ccopy, &cs, PMIX_PROC_CPUSET);
    ok = (PMIX_SUCCESS == rc && NULL != ccopy && NULL != ccopy->source &&
          0 == strcmp("hwloc", ccopy->source) && NULL != ccopy->bitmap &&
          ccopy->bitmap != cs.bitmap &&
          hwloc_bitmap_isequal((hwloc_bitmap_t) cs.bitmap, (hwloc_bitmap_t) ccopy->bitmap) &&
          0 == strcmp("other", cs.source));
    report("PMIx_Data_copy copies a cpuset naming another source, and leaves it naming it", ok);
    if (NULL != ccopy) {
        PMIx_Cpuset_free(ccopy, 1);
    }
    v1.type = PMIX_PROC_CPUSET;
    v1.data.cpuset = &cs;
    PMIX_VALUE_CONSTRUCT(&v2);
    rc = PMIx_Value_xfer(&v2, &v1);
    ok = (PMIX_SUCCESS == rc && NULL != v2.data.cpuset && &cs != v2.data.cpuset &&
          cs.bitmap != v2.data.cpuset->bitmap);
    report("PMIx_Value_xfer copies a cpuset naming another source rather than sharing it", ok);
    if (PMIX_SUCCESS == rc && &cs != v2.data.cpuset) {
        PMIX_VALUE_DESTRUCT(&v2);
    }
    PMIX_VALUE_CONSTRUCT(&v2);
    rc = PMIx_Value_load(&v2, &cs, PMIX_PROC_CPUSET);
    ok = (PMIX_SUCCESS == rc && NULL != v2.data.cpuset && &cs != v2.data.cpuset &&
          cs.bitmap != v2.data.cpuset->bitmap);
    report("PMIx_Value_load copies a cpuset naming another source rather than sharing it", ok);
    if (PMIX_SUCCESS == rc && &cs != v2.data.cpuset) {
        PMIX_VALUE_DESTRUCT(&v2);
    }

    /* the same for a topology - this one is the library's, lent */
    bare.source = NULL;
    bare.topology = topo->topology;
    rc = PMIx_Data_copy((void **) &tcopy, &bare, PMIX_TOPO);
    ok = (PMIX_SUCCESS == rc && NULL != tcopy && NULL != tcopy->source &&
          0 == strcmp("hwloc", tcopy->source) && NULL != tcopy->topology &&
          tcopy->topology != bare.topology);
    report("PMIx_Data_copy copies a topology with no source", ok);
    if (NULL != tcopy) {
        PMIx_Topology_free(tcopy, 1);
    }
    v1.type = PMIX_TOPO;
    v1.data.topo = &bare;
    PMIX_VALUE_CONSTRUCT(&v2);
    rc = PMIx_Value_xfer(&v2, &v1);
    ok = (PMIX_SUCCESS == rc && NULL != v2.data.topo && &bare != v2.data.topo &&
          bare.topology != v2.data.topo->topology);
    report("PMIx_Value_xfer copies a topology with no source rather than sharing it", ok);
    if (PMIX_SUCCESS == rc && &bare != v2.data.topo) {
        PMIX_VALUE_DESTRUCT(&v2);
    }

    /* and one naming another source */
    bare.source = (char *) "other";
    PMIX_VALUE_CONSTRUCT(&v2);
    rc = PMIx_Value_xfer(&v2, &v1);
    ok = (PMIX_SUCCESS == rc && NULL != v2.data.topo && &bare != v2.data.topo &&
          bare.topology != v2.data.topo->topology && NULL != v2.data.topo->source &&
          0 == strcmp("hwloc", v2.data.topo->source) && 0 == strcmp("other", bare.source));
    report("PMIx_Value_xfer copies a topology naming another source rather than sharing it", ok);
    if (PMIX_SUCCESS == rc && &bare != v2.data.topo) {
        PMIX_VALUE_DESTRUCT(&v2);
    }

out:
    PMIX_CPUSET_DESTRUCT(&cs);
    PMIX_CPUSET_DESTRUCT(&named);
}

/* PMIx_Value_xfer reports a cpuset copy that fails, as it does for every
 * other type. A flat cpuset - the form a segment holds - whose list does
 * not parse cannot be rebuilt; the transfer used to report success and
 * leave the destination's cpuset unset. */
static void test_cpuset_xfer_reports_failure(void)
{
    pmix_cpuset_t flat;
    pmix_value_t src, dst;
    pmix_status_t rc;

    flat.source = (char *) PMIX_HWLOC_FLAT_SOURCE;
    flat.bitmap = (void *) "not a list";
    PMIX_VALUE_CONSTRUCT(&src);
    PMIX_VALUE_CONSTRUCT(&dst);
    src.type = PMIX_PROC_CPUSET;
    src.data.cpuset = &flat;
    rc = PMIx_Value_xfer(&dst, &src);
    report("PMIx_Value_xfer reports a cpuset it could not copy", PMIX_SUCCESS != rc);
    if (PMIX_SUCCESS == rc) {
        PMIX_VALUE_DESTRUCT(&dst);
    }
}

/* A source named in the structure handed to PMIx_Load_topology is a
 * request for hwloc's topology, whatever it says, and its version is not
 * compared: a caller handing back the very source the call reported
 * ("hwloc:2.12.2") used to be refused, because the library's own copy
 * says just "hwloc". The caller's source is left as it was. */
static void test_load_topology_request(const pmix_topology_t *mine)
{
    const char *asks[] = {"hwloc", "hwloc:2.12.2", "HWLOC:0.0", "someoneelse"};

    for (size_t k = 0; k < sizeof(asks) / sizeof(asks[0]); k++) {
        pmix_topology_t t = PMIX_TOPOLOGY_STATIC_INIT;
        char *ask = strdup(asks[k]);
        pmix_status_t rc;
        int ok;

        t.source = ask;
        rc = PMIx_Load_topology(&t);
        ok = (PMIX_SUCCESS == rc && mine->topology == t.topology && ask == t.source &&
              0 == strcmp(asks[k], t.source));
        if (!ok) {
            fprintf(stdout, "    requested \"%s\": rc=%s\n", asks[k], PMIx_Error_string(rc));
        }
        report("PMIx_Load_topology serves any requested source", ok);
        /* the library's topology is lent: this frees only the source */
        PMIx_Topology_destruct(&t);
    }

    /* except the library's flat form, which would call the topology XML */
    {
        pmix_topology_t t = PMIX_TOPOLOGY_STATIC_INIT;
        pmix_status_t rc;

        t.source = (char *) PMIX_HWLOC_FLAT_SOURCE;
        rc = PMIx_Load_topology(&t);
        report("PMIx_Load_topology refuses a request labeled with the flat form",
               PMIX_ERR_BAD_PARAM == rc && NULL == t.topology);
    }
}

int main(int argc, char **argv)
{
    pmix_status_t rc;
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    fprintf(stdout, "\n=== src/hwloc datatype unit tests ===\n\n");

    /* obtain the local topology for the this-system topology tests */
    rc = PMIx_Load_topology(&topo);
    if (PMIX_SUCCESS != rc || NULL == topo.topology) {
        fprintf(stdout, "SKIP: no hwloc topology available (%s)\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 77;
    }

    /* type-level tests that do not need a specific topology */
    test_cpuset_pack_unpack();
    test_cpuset_copy();
    test_cpuset_get_size();
    test_cpuset_get_size_unbound();
    test_cpuset_parse_bad_input();
    test_load_topology_request(&topo);
    test_cpuset_index_limit();
    test_cpuset_array_limit();
    test_topology_xml_limits();
    test_cpuset_string_bad_source();
    test_relative_locality();
    test_empty_topology_value();
    test_topology_value_compare();
    test_cpuset_value_compare();
    test_locality_generator_to_consumer();
    test_compute_distances_bad_params();
    test_compute_distances_range();
    test_compute_distances_from_device();
    test_topology_print_wide();
    test_hwloc_array_compare(&topo);
    test_source_prefix_compare(&topo);
    test_unbound_cpuset();
    test_cpuset_xfer_reports_failure();
    test_unsourced(&topo);

    /* the machine's own topology */
    run_topology_suite(&topo, "local", 1);

    /* every topology shipped in test/topologies */
#ifdef PMIX_TEST_TOPO_DIR
    {
        const char *files[] = {
            "test-topo.xml", "test-topo2.xml", "aws-p5en.xml", "aws-p6-b200.xml",
            "cn5k-hfi.xml", "drm-4gpu.xml", "intel-4gpu.xml", "intel-flat-4gpu.xml",
            "mi350-bcm57608.xml", "multi-rc.xml", "nvml-4gpu.xml", "opa-hfi.xml",
            "rdma-fabrics.xml", "slingshot.xml", "unnamed-osdev.xml"};
        size_t i;
        for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
            char path[2048];
            pmix_topology_t ft = PMIX_TOPOLOGY_STATIC_INIT;
            snprintf(path, sizeof(path), "%s/%s", PMIX_TEST_TOPO_DIR, files[i]);
            if (0 != load_topo_file(path, &ft)) {
                fprintf(stdout, "  SKIP: could not load %s\n", path);
                continue;
            }
            run_topology_suite(&ft, files[i], 0);
            PMIx_Topology_destruct(&ft);
        }
    }
#endif

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);

    PMIx_server_finalize();

    return (nfail > 0) ? 1 : 0;
}
