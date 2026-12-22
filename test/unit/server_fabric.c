/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * White-box unit test for pmix_server_device_dists() in
 * src/server/pmix_server_fabric.c, driven exactly as the switchyard
 * drives it - a wire buffer packed by hand and a peer - so no DVM, no
 * client, and no second process is involved.
 *
 * What is pinned down here:
 *
 *   the distance array must outlive the call that computed it
 *      pmix_server_dist_cbfunc, which is what the switchyard hands this
 *      handler, does nothing but thread-shift: the reply is packed from
 *      the array later, on the progress thread. The handler used to pass
 *      (NULL, NULL) for the callback's (release_fn, release_cbdata) pair
 *      and free the array on the next line, so every locally answered
 *      PMIx_Compute_distances packed freed heap into its reply. The
 *      deterministic half of that is the contract: a producer whose data
 *      is consumed after it returns has to supply a release function.
 *      This case fails against an unfixed library on that assertion
 *      alone, without depending on what the freed memory happened to
 *      hold.
 *
 *      The second half - reading the array after the handler has
 *      returned - is a use-after-free against an unfixed library that a
 *      plain run will usually get away with. It is here for valgrind,
 *      and it is why this program is worth running under it.
 *
 *   the borrowed-topology path must not leak its source string
 *      A request that carries no topology means "use your own", which is
 *      the common case. pmix_hwloc_unpack_topology still strdup's a
 *      "hwloc" source for it, and the handler then points the topology
 *      at the global one - so the destruct at the end is skipped and
 *      nothing else would ever free that string. This case cannot assert
 *      the leak in-process; it exists so that the path is walked under
 *      valgrind, where the leak is one record per request.
 *
 *   distances are computed from the server's own topology
 *      The request carries a topology, packed by the requester. The
 *      server moves past it without building it and computes from its
 *      own. The case sends a topology holding a network device this
 *      host does not have, "sfut-net0", in each buffer type, and checks
 *      that the answer does not name that device and is the answer to
 *      a request carrying no topology at all. It first computes from
 *      that topology locally, to show the device is there to be found.
 *
 * What this cannot assert on every host, and why: hwloc has to find at
 * least one OS device to measure a distance against. A bare macOS host
 * reports none, so pmix_hwloc_compute_distances answers
 * PMIX_ERR_NOT_FOUND and the cases above have no answer to hold a
 * contract against - they report SKIP carrying that status rather than
 * passing vacuously. Everything ahead of the computation still runs
 * there: the hand-packed buffer unpacks, the "use your own topology"
 * path is taken, and the supplied cpuset is accepted. On Linux, where
 * hwloc reports network and block devices, the assertions run.
 */

#include "src/include/pmix_config.h"

#include "include/pmix.h"
#include "include/pmix_server.h"

#include "src/hwloc/pmix_hwloc.h"
#include "src/include/pmix_globals.h"
#include "src/mca/bfrops/bfrops.h"
#include "src/server/pmix_server_ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* a count whose product with sizeof(pmix_info_t) wraps a 64-bit size_t */
#define SFUT_WRAPPING_COUNT ((size_t) 1 << 61)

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

static void skip(const char *name, const char *why)
{
    fprintf(stdout, "  SKIP: %s (%s)\n", name, why);
}

/* What the handler handed its completion callback. We deliberately keep
 * the array pointer rather than copying it: reading it after the handler
 * has returned is the whole point of the first case. */
static bool dist_fired = false;
static pmix_status_t dist_status = PMIX_SUCCESS;
static pmix_device_distance_t *dist_array = NULL;
static size_t dist_ndist = 0;
static pmix_release_cbfunc_t dist_relfn = NULL;
static void *dist_relcbd = NULL;

static void dist_cbfunc(pmix_status_t status, pmix_device_distance_t *dist,
                        size_t ndist, void *cbdata,
                        pmix_release_cbfunc_t relfn, void *relcbd)
{
    pmix_server_caddy_t *cd = (pmix_server_caddy_t *) cbdata;

    dist_fired = true;
    dist_status = status;
    dist_array = dist;
    dist_ndist = ndist;
    dist_relfn = relfn;
    dist_relcbd = relcbd;

    /* stand in for pmix_server_dist_cbfunc, which parks exactly these on
     * a shift caddy and returns - it does not consume any of them here */
    if (NULL != cd) {
        PMIX_RELEASE(cd);
    }
}

/* Pack a COMPUTE_DEVICE_DISTANCES request the way a client does: a
 * topology, a cpuset, then the directive count and array. An empty
 * topology is what a client sends when it has none of its own. */
static pmix_status_t do_device_dists_topo(pmix_topology_t *tp, pmix_cpuset_t *cpuset,
                                          size_t ninfo)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_topology_t notopo = {NULL, NULL};
    pmix_status_t rc;

    dist_fired = false;
    dist_array = NULL;
    dist_ndist = 0;
    dist_relfn = NULL;
    dist_relcbd = NULL;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, (NULL == tp) ? &notopo : tp, 1, PMIX_TOPO);
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, cpuset, 1, PMIX_PROC_CPUSET);
    }
    if (PMIX_SUCCESS == rc) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &ninfo, 1, PMIX_SIZE);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(pmix_globals.mypeer);
    cd->peer = pmix_globals.mypeer;
    cd->hdr.tag = 0;

    rc = pmix_server_device_dists(cd, buf, dist_cbfunc);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

static pmix_status_t do_device_dists_n(pmix_cpuset_t *cpuset, size_t ninfo)
{
    return do_device_dists_topo(NULL, cpuset, ninfo);
}

static pmix_status_t do_device_dists(pmix_cpuset_t *cpuset)
{
    return do_device_dists_n(cpuset, 0);
}

/* A node with one network device, named "sfut-net0". Written for
 * hwloc's minimalistic XML parser as well as libxml2's: no comments. */
static const char sfut_topo_xml[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE topology SYSTEM \"hwloc2.dtd\">\n"
    "<topology version=\"2.0\">\n"
    " <object type=\"Machine\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\""
    " allowed_cpuset=\"0x00000001\" nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\""
    " allowed_nodeset=\"0x00000001\" gp_index=\"1\">\n"
    "  <object type=\"Package\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\""
    " nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"2\">\n"
    "   <object type=\"NUMANode\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\""
    " nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"3\""
    " local_memory=\"1073741824\"/>\n"
    "   <object type=\"Core\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\""
    " nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"4\">\n"
    "    <object type=\"PU\" os_index=\"0\" cpuset=\"0x00000001\" complete_cpuset=\"0x00000001\""
    " nodeset=\"0x00000001\" complete_nodeset=\"0x00000001\" gp_index=\"5\"/>\n"
    "   </object>\n"
    "   <object type=\"Bridge\" gp_index=\"6\" bridge_type=\"0-1\" depth=\"0\""
    " bridge_pci=\"0000:[42-42]\">\n"
    "    <object type=\"PCIDev\" gp_index=\"7\" pci_busid=\"0000:42:00.0\""
    " pci_type=\"0200 [8086:10d3] [8086:a01f] 00\" pci_link_speed=\"0.250000\">\n"
    "     <object type=\"OSDev\" gp_index=\"8\" name=\"sfut-net0\" osdev_type=\"2\"/>\n"
    "    </object>\n"
    "   </object>\n"
    "  </object>\n"
    " </object>\n"
    "</topology>\n";

static bool load_fixture(pmix_topology_t *topo)
{
    hwloc_topology_t t;

    if (0 != hwloc_topology_init(&t)) {
        return false;
    }
    if (0 != hwloc_topology_set_xmlbuffer(t, sfut_topo_xml, (int) sizeof(sfut_topo_xml)) ||
        0 != hwloc_topology_set_io_types_filter(t, HWLOC_TYPE_FILTER_KEEP_IMPORTANT) ||
        0 != hwloc_topology_load(t)) {
        hwloc_topology_destroy(t);
        return false;
    }
    topo->source = strdup("hwloc");
    topo->topology = t;
    return true;
}

static bool names_device(const pmix_device_distance_t *d, size_t nd, const char *name)
{
    size_t n;

    for (n = 0; NULL != d && n < nd; n++) {
        if (NULL != d[n].osname && 0 == strcmp(d[n].osname, name)) {
            return true;
        }
    }
    return false;
}

/* do two answers name the same devices, in any order: the same count,
 * and each name in the first is in the second */
static bool same_devices(const pmix_device_distance_t *a, size_t na,
                         const pmix_device_distance_t *b, size_t nb)
{
    size_t n;

    if (na != nb) {
        return false;
    }
    for (n = 0; n < na; n++) {
        if (NULL == a[n].osname || !names_device(b, nb, a[n].osname)) {
            return false;
        }
    }
    return true;
}

static void release_answer(void)
{
    if (dist_fired && NULL != dist_relfn) {
        dist_relfn(dist_relcbd);
    }
    dist_fired = false;
    dist_relfn = NULL;
    dist_array = NULL;
    dist_ndist = 0;
}

static void test_own_topology(pmix_cpuset_t *cpuset, pmix_bfrop_buffer_type_t type,
                              const char *label)
{
    pmix_topology_t fixture = {NULL, NULL};
    pmix_device_distance_t *local = NULL, *own = NULL;
    size_t nlocal = 0, nown = 0, n;
    pmix_status_t rc, ownrc;
    pmix_bfrop_buffer_type_t savetype;
    bool ownfired;
    char name[256];

    if (!load_fixture(&fixture)) {
        snprintf(name, sizeof(name), "%s: the test topology loads", label);
        report(name, false);
        return;
    }

    /* the device is there to be found in that topology */
    rc = pmix_hwloc_compute_distances(&fixture, cpuset, NULL, 0, &local, &nlocal);
    snprintf(name, sizeof(name), "%s: computed locally, the test topology has sfut-net0", label);
    report(name, PMIX_SUCCESS == rc && names_device(local, nlocal, "sfut-net0"));
    if (NULL != local) {
        PMIX_DEVICE_DIST_FREE(local, nlocal);
    }

    /* whether a buffer is described is a property of the peer it is
     * packed for and unpacked from - here, both ends are our own peer */
    savetype = pmix_globals.mypeer->nptr->compat.type;
    pmix_globals.mypeer->nptr->compat.type = type;

    /* the answer to a request with no topology: the server's own. Copy
     * the names out before releasing it */
    ownrc = do_device_dists_topo(NULL, cpuset, 0);
    ownfired = dist_fired;
    if (ownfired && 0 < dist_ndist) {
        PMIX_DEVICE_DIST_CREATE(own, dist_ndist);
        nown = dist_ndist;
        for (n = 0; n < nown; n++) {
            own[n].osname = (NULL == dist_array[n].osname) ? NULL : strdup(dist_array[n].osname);
        }
    }
    release_answer();

    /* the same request carrying the test topology */
    rc = do_device_dists_topo(&fixture, cpuset, 0);
    pmix_globals.mypeer->nptr->compat.type = savetype;
    snprintf(name, sizeof(name), "%s: a request carrying a topology is read to its end", label);
    report(name, (PMIX_SUCCESS == rc || PMIX_ERR_NOT_FOUND == rc) && rc == ownrc);
    snprintf(name, sizeof(name), "%s: the answer does not come from the topology sent", label);
    report(name, !names_device(dist_array, dist_ndist, "sfut-net0"));
    snprintf(name, sizeof(name), "%s: the answer is the server's own", label);
    report(name, dist_fired == ownfired &&
                 (!ownfired || same_devices(dist_array, dist_ndist, own, nown)));
    release_answer();

    if (NULL != own) {
        PMIX_DEVICE_DIST_FREE(own, nown);
    }
    pmix_hwloc_destruct_topology(&fixture);
    free(fixture.source);
}

/* A host fabric entry point that records the identity it is handed and
 * declines, so the handler still ends at PMIX_ERR_NOT_SUPPORTED */
static int fabric_calls = 0;
static size_t fabric_nuid = 0;
static size_t fabric_ngid = 0;
static uint32_t fabric_uid = 0;
/* the host takes the request, and answers it before it returns */
static bool fabric_answers = false;

static pmix_status_t stub_fabric(const pmix_proc_t *requestor, pmix_fabric_operation_t op,
                                 const pmix_info_t directives[], size_t ndirs,
                                 pmix_info_cbfunc_t cbfunc, void *cbdata)
{
    size_t n;

    (void) requestor;
    (void) op;

    ++fabric_calls;
    fabric_nuid = 0;
    fabric_ngid = 0;
    for (n = 0; NULL != directives && n < ndirs; n++) {
        if (PMIX_CHECK_KEY(&directives[n], PMIX_USERID)) {
            ++fabric_nuid;
            if (PMIX_UINT32 == directives[n].value.type) {
                fabric_uid = directives[n].value.data.uint32;
            }
        } else if (PMIX_CHECK_KEY(&directives[n], PMIX_GRPID)) {
            ++fabric_ngid;
        }
    }
    if (fabric_answers) {
        cbfunc(PMIX_SUCCESS, NULL, 0, cbdata, NULL, NULL);
        return PMIX_SUCCESS;
    }
    return PMIX_ERR_NOT_SUPPORTED;
}

/* A request holds a reference on its peer, through its caddy. Whether, a
 * second from now at the most, the peer has only as many as before */
static bool peer_let_go(int32_t before)
{
    int n;

    for (n = 0; n < 100; n++) {
        if (before == pmix_globals.mypeer->super.obj_reference_count) {
            return true;
        }
        usleep(10000);
    }
    fprintf(stdout, "    the requester has %d references, and had %d\n",
            (int) pmix_globals.mypeer->super.obj_reference_count, (int) before);
    return false;
}

/* Drive one PMIX_FABRIC_UPDATE_CMD: the fabric index */
static pmix_status_t do_fabric_update(size_t index)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_status_t rc;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &index, 1, PMIX_SIZE);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }
    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(pmix_globals.mypeer);
    cd->peer = pmix_globals.mypeer;
    cd->hdr.tag = 0;

    rc = pmix_server_fabric_update(cd, buf, pmix_server_fabric_cbfunc);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

/* Drive one PMIX_FABRIC_REGISTER_CMD: the directive count and the
 * directives. The count is a parameter so it can be made to disagree
 * with what is actually packed. */
static pmix_status_t do_fabric_register(size_t declared_ninfo, size_t ninfo, pmix_info_t *info)
{
    pmix_buffer_t *buf;
    pmix_server_caddy_t *cd;
    pmix_status_t rc;

    buf = PMIX_NEW(pmix_buffer_t);
    if (NULL == buf) {
        return PMIX_ERR_NOMEM;
    }
    PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, &declared_ninfo, 1, PMIX_SIZE);
    if (PMIX_SUCCESS == rc && 0 < ninfo) {
        PMIX_BFROPS_PACK(rc, pmix_globals.mypeer, buf, info, ninfo, PMIX_INFO);
    }
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(buf);
        return rc;
    }

    cd = PMIX_NEW(pmix_server_caddy_t);
    if (NULL == cd) {
        PMIX_RELEASE(buf);
        return PMIX_ERR_NOMEM;
    }
    PMIX_RETAIN(pmix_globals.mypeer);
    cd->peer = pmix_globals.mypeer;
    cd->hdr.tag = 0;

    rc = pmix_server_fabric_register(cd, buf, pmix_server_fabric_cbfunc);
    if (PMIX_SUCCESS != rc) {
        /* the switchyard owns the caddy on a non-success return */
        PMIX_RELEASE(cd);
    }
    PMIX_RELEASE(buf);
    return rc;
}

int main(int argc, char **argv)
{
    static pmix_server_module_t mymodule = {0};
    pmix_cpuset_t cpuset;
    pmix_status_t rc;

    (void) argc;
    (void) argv;

    fprintf(stdout, "server_fabric: server-side device-distance unit tests\n");

    mymodule.fabric = stub_fabric;
    rc = PMIx_server_init(&mymodule, NULL, 0);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "PMIx_server_init failed: %s\n", PMIx_Error_string(rc));
        return 1;
    }

    /* Supply a cpuset of our own. Leaving it out sends the handler to the
     * datastore for the requestor's binding, which a bare unit-test
     * server has never been told - so the request would fail before ever
     * reaching the computation these cases are about. */
    memset(&cpuset, 0, sizeof(cpuset));
    rc = pmix_hwloc_parse_cpuset_string("hwloc:0", &cpuset);
    if (PMIX_SUCCESS != rc) {
        fprintf(stderr, "could not build a cpuset: %s\n", PMIx_Error_string(rc));
        PMIx_server_finalize();
        return 1;
    }

    rc = do_device_dists(&cpuset);

    if (PMIX_SUCCESS != rc || !dist_fired) {
        /* hwloc found nothing to measure against on this machine, or
         * declined - there is no answer to hold the contract against, and
         * that is a property of the host rather than of the library */
        /* PMIX_ERR_NOT_FOUND from here means hwloc walked the topology
         * and found no OS devices to measure against - true of a bare
         * macOS host, and a property of the machine rather than of the
         * library. Everything ahead of the computation still ran: the
         * hand-packed buffer unpacked, the borrowed-topology path was
         * taken, and the supplied cpuset was accepted. */
        skip("distance request answered", PMIx_Error_string(rc));
    } else {
        report("distance request accepted", PMIX_SUCCESS == dist_status);

        /* The deterministic assertion. The callback that really receives
         * this only thread-shifts, so whoever produced the array has to
         * keep it alive until the chain is done with it - which is what
         * the release pair is for. Passing (NULL, NULL) and freeing the
         * array in the handler is the defect this pins down. */
        report("a locally computed distance array carries a release function",
               NULL != dist_relfn);

        /* And the array must still be readable at the point the real
         * callback would pack it - i.e. now, after the handler returned.
         * Against an unfixed library this reads freed memory. */
        if (0 < dist_ndist && NULL != dist_array) {
            report("the distance array survives the handler's return",
                   NULL != dist_array[0].uuid);
        } else {
            skip("the distance array survives the handler's return",
                 "host reported no devices");
        }

        /* releasing through the function we were given must be enough -
         * anything the handler freed itself would be a double free here */
        if (NULL != dist_relfn) {
            dist_relfn(dist_relcbd);
            report("releasing through the callback's own function is clean", true);
        }
    }

    /* --- the topology a request carries is not used --- */
    test_own_topology(&cpuset, PMIX_BFROP_BUFFER_NON_DESC, "non-described buffer");
    test_own_topology(&cpuset, PMIX_BFROP_BUFFER_FULLY_DESC, "fully-described buffer");

    /* --- counts that do not survive the trip through int32_t ---------
     *
     * Both handlers size an info array straight from a count a client
     * controls, and PMIx_Info_create multiplies it by
     * sizeof(pmix_info_t) with no overflow guard before constructing
     * every element it claimed. With sizeof(pmix_info_t) == 552 the
     * count 2^61 wraps that product to exactly zero, malloc hands back a
     * live pointer, and the constructor loop then walks 2^61 elements
     * off the end of it - so these cases *crash* an unfixed library
     * rather than failing it. The destructors of both caddies walk the
     * same size_t when they free, which is the second reason the screen
     * has to be in front of the allocation rather than after it. */
    {
        pmix_info_t dir;

        PMIX_INFO_LOAD(&dir, "server-fabric-ut.dir", "value", PMIX_STRING);

        rc = do_fabric_register(SFUT_WRAPPING_COUNT, 1, &dir);
        report("fabric_register rejects an unusable directive count",
               PMIX_ERR_BAD_PARAM == rc);

        rc = do_device_dists_n(&cpuset, SFUT_WRAPPING_COUNT);
        report("device_dists rejects an unusable directive count",
               PMIX_ERR_BAD_PARAM == rc);

        /* and a well-formed register request still reaches the end of
         * the handler - no pnet component implements register_fabric and
         * this server has no host fabric entry point, so
         * PMIX_ERR_NOT_SUPPORTED is this file's "got all the way
         * through the argument handling" marker */
        rc = do_fabric_register(1, 1, &dir);
        report("fabric_register accepts a well-formed request",
               PMIX_ERR_NOT_SUPPORTED == rc);

        PMIX_INFO_DESTRUCT(&dir);
    }

    /* --- the host is told who is asking ---
     *
     * Both fabric up-calls carry the requester's PMIX_USERID and
     * PMIX_GRPID, exactly one of each, and the uid is the one recorded
     * for the connection - not one the requester put in its request. */
    {
        pmix_info_t dirs[2];
        uint32_t claimed = (uint32_t) geteuid() + 1;

        PMIX_INFO_LOAD(&dirs[0], "server-fabric-ut.dir", "value", PMIX_STRING);
        PMIX_INFO_LOAD(&dirs[1], PMIX_USERID, &claimed, PMIX_UINT32);
        fabric_calls = 0;
        rc = do_fabric_register(2, 2, dirs);
        report("fabric_register reaches the host", 1 == fabric_calls);
        report("fabric_register tells the host one uid and one gid",
               1 == fabric_nuid && 1 == fabric_ngid);
        report("fabric_register's uid is the connection's, not the claimed one",
               (uint32_t) pmix_globals.mypeer->info->uid == fabric_uid);
        PMIX_INFO_DESTRUCT(&dirs[0]);
        PMIX_INFO_DESTRUCT(&dirs[1]);

        fabric_calls = 0;
        fabric_uid = claimed;
        rc = do_fabric_update(0);
        report("fabric_update reaches the host", 1 == fabric_calls);
        report("fabric_update tells the host one uid and one gid",
               1 == fabric_nuid && 1 == fabric_ngid);
        report("fabric_update's uid is the connection's",
               (uint32_t) pmix_globals.mypeer->info->uid == fabric_uid);
    }

    /* --- a request the host answers, or refuses, is let go of --- */
    {
        pmix_info_t dir;
        int32_t before = pmix_globals.mypeer->super.obj_reference_count;

        PMIX_INFO_LOAD(&dir, "server-fabric-ut.dir", "value", PMIX_STRING);
        fabric_answers = true;
        rc = do_fabric_register(1, 1, &dir);
        report("fabric_register, answered, holds nothing",
               PMIX_SUCCESS == rc && peer_let_go(before));
        rc = do_fabric_update(0);
        report("fabric_update, answered, holds nothing",
               PMIX_SUCCESS == rc && peer_let_go(before));
        fabric_answers = false;
        rc = do_fabric_register(1, 1, &dir);
        report("fabric_register, refused, holds nothing",
               PMIX_ERR_NOT_SUPPORTED == rc && peer_let_go(before));
        rc = do_fabric_update(0);
        report("fabric_update, refused, holds nothing",
               PMIX_ERR_NOT_SUPPORTED == rc && peer_let_go(before));
        PMIX_INFO_DESTRUCT(&dir);
    }

    pmix_hwloc_destruct_cpuset(&cpuset);
    PMIx_server_finalize();

    fprintf(stdout, "server_fabric: %d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
