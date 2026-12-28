/* -*- Mode: C; c-basic-offset:4 ; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * Unit tests for pmix_hwloc_get_devices().
 *
 * Device enumeration is a pure function of a topology plus a type, so it is
 * fully testable against the XML topologies in PMIX_TEST_TOPO_DIR with no
 * server, no client and no real hardware.
 *
 * What the two shipped topologies are good for:
 *
 *   test-topo2 carries the case the whole design turns on.  One PCI
 *   function (0000:63:00.0) exposes THREE OS devices - a DRM card node, a
 *   DRM render node, and the vendor compute node "rsmi0" - and they are one
 *   GPU, not three.  A second function (0000:02:00.0) is a plain display
 *   controller with only a card node: hwloc reports it with the same osdev
 *   type as the real GPU, and it must not be counted.  So "how many GPUs?"
 *   has one right answer here, 1, and three plausible wrong ones - 2, 3 and
 *   4.
 *
 *   test-topo is the degenerate shape: all six of its PCI devices hang off
 *   one Group of a four-group machine, so "near this device" distinguishes
 *   nothing.  It also separates two properties that are easy to conflate -
 *   four of its OS devices have no PCI ancestor (the "sorts last" rule) and
 *   three resolve no locality narrower than the machine itself, and those
 *   are not the same three.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "src/include/pmix_globals.h"
#include "src/hwloc/pmix_hwloc.h"
#include "src/util/pmix_argv.h"

#include <hwloc.h>

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The node whose topology we claim to be reading.  Deliberately NOT the
 * hostname this test process is running under: a device uuid names the node
 * the device lives on, and the two are the same only when the topology is
 * the local one.  Every enumeration below therefore says whose topology it
 * has, exactly as a mapper reading another node's topology must. */
#define TESTHOST "test-node-01"

static int failures = 0;
static int checks = 0;

static void ok(bool cond, const char *what)
{
    ++checks;
    if (!cond) {
        ++failures;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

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
    /* the I/O objects are the entire point here */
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

static void free_topo(pmix_topology_t *topo)
{
    if (NULL != topo->topology) {
        hwloc_topology_destroy((hwloc_topology_t) topo->topology);
        topo->topology = NULL;
    }
    if (NULL != topo->source) {
        free(topo->source);
        topo->source = NULL;
    }
}

/* is the array ordered by busid, with the PCI-less entries last? */
static bool ordered_by_busid(pmix_hwloc_device_t *devs, size_t n)
{
    size_t i;
    bool seen_null = false;

    for (i = 0; i < n; i++) {
        if (NULL == devs[i].busid) {
            seen_null = true;
            continue;
        }
        if (seen_null) {
            return false; /* a PCI device after a PCI-less one */
        }
        if (0 < i && NULL != devs[i - 1].busid
            && 0 <= strcmp(devs[i - 1].busid, devs[i].busid)) {
            return false;
        }
    }
    return true;
}

static void test_topo2(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, i;
    char path[1024];
    pmix_status_t rc;

    snprintf(path, sizeof(path), "%s/test-topo2.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
        return;
    }

    /* THE case: one GPU, not two (the display controller) and not three or
     * four (the extra OS devices on the same function) */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc, "topo2: gpu enumeration succeeds");
    ok(1 == ndevs, "topo2: exactly one compute GPU");
    if (1 == ndevs) {
        /* the vendor compute node is the most useful name, so it wins over
         * the card and render nodes on the same function */
        ok(NULL != devs[0].dev.osname && 0 == strcmp(devs[0].dev.osname, "rsmi0"),
           "topo2: the GPU is named by its vendor compute node");
        ok(NULL != devs[0].busid && 0 == strcmp(devs[0].busid, "0000:63:00.0"),
           "topo2: the GPU reports its PCI function");
        ok(NULL != devs[0].dev.uuid && 0 == strncmp(devs[0].dev.uuid, "gpu://", 6),
           "topo2: the GPU uuid uses the gpu:// grammar");
        ok(NULL != devs[0].locality && NULL != devs[0].locality->cpuset,
           "topo2: the GPU has a locality with a cpuset");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* lookup by name, and by a name that is not there */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, "rsmi0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "topo2: gpu by osname finds it");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, "no-such-device", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 0 == ndevs,
       "topo2: an unknown device name is empty, not an error");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* Naming a device that shares its PCI function with another: mlx5_0 and
     * ib0 are one device, and only one of the two names it.  Asking for
     * either has to find it, or "--map-by device=mlx5_0" - the whole reason
     * a caller names a device - finds nothing on a machine where the
     * network device happened to sort first. */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, "mlx5_0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "topo2: the fabric device is found by its own name");
    if (1 == ndevs) {
        ok(NULL != devs[0].dev.osname && 0 == strcmp(devs[0].dev.osname, "mlx5_0"),
           "topo2: and it is reported under the name that was asked for");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, "ib0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "topo2: the network device on that same function too");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* the fabric and network devices sit on different functions */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_OPENFABRICS, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "topo2: one openfabrics device");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 2 == ndevs, "topo2: two network devices");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* The dedup rule, stated as a subtraction: one of those two network
     * devices (ib0) shares its PCI function with the openfabrics device
     * (mlx5_0).  Asked for both types at once they are one device, so the
     * union is 2 rather than the 3 an OS-device count would give. */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK | PMIX_DEVTYPE_OPENFABRICS,
                                NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 2 == ndevs,
       "topo2: network+openfabrics dedup to one device per PCI function");
    if (2 == ndevs) {
        /* Which of the two OS devices names the shared function is not a
         * detail: "mlx5_0" is what UCX_NET_DEVICES, NCCL_IB_HCA and
         * FI_VERBS_DEVICE_NAME accept and "ib0" is what none of them
         * accepts, so an assignment named the other way cannot be acted
         * on.  hwloc lists ib0 first on this function, so the answer here
         * is the preference rule doing its job rather than iteration order
         * agreeing with it. */
        for (i = 0; i < ndevs; i++) {
            if (NULL != devs[i].busid && 0 == strcmp(devs[i].busid, "0000:64:00.0")) {
                break;
            }
        }
        ok(i < ndevs, "topo2: the HCA function is in the deduped result");
        if (i < ndevs) {
            ok(NULL != devs[i].dev.osname && 0 == strcmp(devs[i].dev.osname, "mlx5_0"),
               "topo2: the openfabrics name wins over the network one");
            ok(NULL != devs[i].selector && 0 == strcmp(devs[i].selector, "mlx5_0"),
               "topo2: and a NIC's selector is that name");
            ok(0x15b3 == devs[i].pci_vendor && 0x207 == devs[i].pci_class,
               "topo2: the PCI ids come back with it");
        }
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* A plain ethernet controller is a network device too, and it must not
     * answer to the InfiniBand class - that pair is how a pnet component
     * tells its own hardware from somebody else's. */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK, "enp67s0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "topo2: the ethernet controller is found by name");
    if (1 == ndevs) {
        ok(NULL != devs[0].selector && 0 == strcmp(devs[0].selector, "enp67s0"),
           "topo2: its selector is its own name");
        ok(0x8086 == devs[0].pci_vendor && 0x200 == devs[0].pci_class,
           "topo2: and its PCI class is ethernet, not InfiniBand");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* everything, in PCI order */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc, "topo2: enumerating every type succeeds");
    ok(0 < ndevs, "topo2: every-type enumeration is non-empty");
    ok(ordered_by_busid(devs, ndevs), "topo2: devices come back in PCI bus order");
    pmix_hwloc_release_devices(devs, ndevs);

    free_topo(&topo);
}

static void test_topo1(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, i, nnopci = 0, nmachine = 0;
    char path[1024];
    pmix_status_t rc;
    hwloc_obj_t shared = NULL, root;
    bool all_same = true;

    snprintf(path, sizeof(path), "%s/test-topo.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
        return;
    }

    /* this topology has no GPU at all - an empty result, not an error */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 0 == ndevs, "topo1: no GPUs is empty, not an error");
    ok(NULL == devs, "topo1: an empty result hands back no array");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 0 < ndevs, "topo1: devices are found");
    ok(ordered_by_busid(devs, ndevs), "topo1: devices come back in PCI bus order");

    /* Every PCI device on this machine hangs off one Group of four - the
     * degenerate-locality shape, where "near this device" says nothing
     * because they are all equally near.  The devices with no PCI ancestor
     * resolve all the way up to the machine, which is the other shape a
     * caller has to cope with: a device with no locality narrower than the
     * node. */
    root = hwloc_get_root_obj((hwloc_topology_t) topo.topology);
    for (i = 0; i < ndevs; i++) {
        ok(NULL != devs[i].locality, "topo1: every device resolves a locality");
        if (NULL == devs[i].locality) {
            continue;
        }
        if (devs[i].locality == root) {
            /* nothing narrower than the whole node is local to it */
            ++nmachine;
        }
        if (NULL == devs[i].busid) {
            ++nnopci;
            continue;
        }
        if (NULL == shared) {
            shared = devs[i].locality;
        } else if (shared != devs[i].locality) {
            all_same = false;
        }
    }
    ok(0 < nnopci, "topo1: some devices have no PCI ancestor");
    /* Having no PCI ancestor and having no locality are different things:
     * this topology has a device of each kind, and one that is both. */
    ok(0 < nmachine, "topo1: some devices are local to nothing narrower than the node");
    ok(NULL != shared && shared != root,
       "topo1: the PCI devices have a locality narrower than the machine");
    ok(all_same, "topo1: every PCI device shares one locality (degenerate case)");

    pmix_hwloc_release_devices(devs, ndevs);
    free_topo(&topo);
}

/* The enumerator and the distance array are handed to the same application:
 * one says which devices exist, the other how far away they are.  A device
 * the two disagree about - in name, or in existence - is worse than either
 * answer alone, because nothing the application can do will reconcile them.
 * Since compute_distances() is built on get_devices(), that agreement is
 * structural; this pins it so it stays that way. */
static void test_distances_agree(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_cpuset_t cpuset = PMIX_CPUSET_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    pmix_device_distance_t *dist = NULL;
    size_t ndevs = 0, ndist = 0, i, j;
    char path[1024];
    pmix_status_t rc;
    bool matched;
    hwloc_topology_t t;

    snprintf(path, sizeof(path), "%s/test-topo2.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
        return;
    }
    t = (hwloc_topology_t) topo.topology;

    /* bind to the whole machine so every device is measurable */
    cpuset.source = strdup("hwloc");
    cpuset.bitmap = hwloc_bitmap_dup(hwloc_get_root_obj(t)->cpuset);

    /* pmix_globals.hostname, not TESTHOST, and that is the point: distances
     * are only ever computed for the local node, so this is the one caller
     * whose hostname is not a choice.  Handing the enumerator anything else
     * here would make the two disagree on every uuid. */
    rc = pmix_hwloc_get_devices(&topo, pmix_globals.hostname,
                                PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_NETWORK
                                       | PMIX_DEVTYPE_OPENFABRICS,
                                NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 0 < ndevs, "agree: the enumerator finds devices");

    rc = pmix_hwloc_compute_distances(&topo, &cpuset, NULL, 0, &dist, &ndist);
    ok(PMIX_SUCCESS == rc, "agree: distances computed");
    ok(ndist == ndevs, "agree: the two report the same number of devices");

    /* every device the enumerator found has a distance entry under the same
     * name - the string an application correlates the two by */
    for (i = 0; i < ndevs; i++) {
        matched = false;
        for (j = 0; j < ndist; j++) {
            if (NULL != dist[j].uuid && NULL != devs[i].dev.uuid
                && 0 == strcmp(dist[j].uuid, devs[i].dev.uuid)) {
                matched = true;
                break;
            }
        }
        ok(matched, "agree: each enumerated device has a distance under the same uuid");
    }

    /* and the GPU is there under its vendor compute node, not dropped for
     * being a coprocessor rather than a "gpu" OS device */
    matched = false;
    for (j = 0; j < ndist; j++) {
        if (NULL != dist[j].osname && 0 == strcmp(dist[j].osname, "rsmi0")) {
            matched = true;
        }
    }
    ok(matched, "agree: the GPU appears in the distances under its compute node");

    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
    }
    pmix_hwloc_release_devices(devs, ndevs);
    hwloc_bitmap_free(cpuset.bitmap);
    free(cpuset.source);
    free_topo(&topo);
}

/* A device uuid names the node the device is on, not the node doing the
 * reading.
 *
 * This is the property that makes the uuid worth carrying at all: a process
 * is handed the uuid of the device it was assigned, computes the same string
 * locally from PMIX_DEVICE_DISTANCES, and correlates the two.  A caller
 * reading a remote topology - the mapper on the head node, which is the only
 * caller that reads one - therefore has to supply the node's name, because
 * the alternative (this process's own hostname) would stamp the head node on
 * every device in the job and nothing would ever correlate.  Enumerating one
 * topology under two names is the whole test.
 *
 * Not every uuid moves, and that is correct rather than an exception to work
 * around: a fabric or network device is named by its own GUIDs or MAC, which
 * identify the card wherever it is plugged in.  Only the grammars that spell
 * a hostname - gpu:// and blk:// - may differ between the two readings, and
 * they must. */
static void test_uuid_names_the_node(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *a = NULL, *b = NULL;
    size_t na = 0, nb = 0, i, nhosted = 0;
    char path[1024], expect[512];
    const char *grammar;
    pmix_status_t rc;
    bool same_osname = true, moved = true, stable = true, named = true;

    snprintf(path, sizeof(path), "%s/test-topo2.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
        return;
    }

    /* a hostname is required, not defaulted: silently substituting the local
     * one is precisely the bug this parameter exists to make impossible */
    rc = pmix_hwloc_get_devices(&topo, NULL, PMIX_DEVTYPE_UNKNOWN, NULL, &a, &na);
    ok(PMIX_ERR_BAD_PARAM == rc, "hostname: a NULL hostname is refused");
    ok(NULL == a && 0 == na, "hostname: a refused call hands back nothing");

    rc = pmix_hwloc_get_devices(&topo, "node-a", PMIX_DEVTYPE_UNKNOWN, NULL, &a, &na);
    ok(PMIX_SUCCESS == rc && 0 < na, "hostname: enumeration as node-a succeeds");
    rc = pmix_hwloc_get_devices(&topo, "node-b", PMIX_DEVTYPE_UNKNOWN, NULL, &b, &nb);
    ok(PMIX_SUCCESS == rc && 0 < nb, "hostname: enumeration as node-b succeeds");
    ok(na == nb, "hostname: one topology yields the same device count either way");

    if (na == nb) {
        for (i = 0; i < na; i++) {
            if (NULL == a[i].dev.osname || NULL == b[i].dev.osname
                || 0 != strcmp(a[i].dev.osname, b[i].dev.osname)) {
                same_osname = false;
            }
            if (NULL == a[i].dev.uuid || NULL == b[i].dev.uuid) {
                same_osname = false;
                continue;
            }
            grammar = NULL;
            if (0 == strncmp(a[i].dev.uuid, "gpu://", 6)) {
                grammar = "gpu";
            } else if (0 == strncmp(a[i].dev.uuid, "blk://", 6)) {
                grammar = "blk";
            }
            if (NULL == grammar) {
                /* named by the hardware itself - it must NOT move */
                if (0 != strcmp(a[i].dev.uuid, b[i].dev.uuid)) {
                    stable = false;
                }
                continue;
            }
            ++nhosted;
            if (0 == strcmp(a[i].dev.uuid, b[i].dev.uuid)) {
                moved = false;
            }
            snprintf(expect, sizeof(expect), "%s://node-a::%s", grammar, a[i].dev.osname);
            if (0 != strcmp(a[i].dev.uuid, expect)) {
                named = false;
            }
            snprintf(expect, sizeof(expect), "%s://node-b::%s", grammar, b[i].dev.osname);
            if (0 != strcmp(b[i].dev.uuid, expect)) {
                named = false;
            }
        }
        ok(same_osname, "hostname: the devices themselves are unchanged");
        /* without this the three checks below would pass on a topology
         * carrying nothing the hostname reaches */
        ok(0 < nhosted, "hostname: the topology has devices whose uuid names a node");
        ok(moved, "hostname: no two nodes share a host-named device uuid");
        ok(stable, "hostname: a device named by its own hardware ids does not move");
        ok(named, "hostname: each uuid names the node it was asked about");
    }

    pmix_hwloc_release_devices(a, na);
    pmix_hwloc_release_devices(b, nb);
    free_topo(&topo);
}

/* The vendor's own identity for a device, which is the only handle a GPU
 * runtime will accept.
 *
 * Three properties, and the middle one is the whole reason this is not a
 * one-line read off the named device:
 *
 *   - nvml-4gpu names each function by "cuda0" (the first vendor compute
 *     node it meets) while NVIDIAUUID lives on the sibling "nvml0" of the
 *     same PCI function.  A scan of the named device alone reports "no
 *     identity" on exactly the machines that have one.
 *   - test-topo2 is the other arrangement - AMDUUID sits on "rsmi0", which
 *     is also the device that names the function - so both paths are
 *     covered rather than just whichever one the first fixture happened to
 *     use.
 *   - drm-4gpu is the same machine as nvml-4gpu seen by an hwloc built
 *     without the vendor backends.  Its GPUs are found and placed exactly
 *     as well; they simply cannot be named, and NULL is the honest answer
 *     rather than a failure.
 */
static void test_vendor_identity(const char *dir)
{
    struct {
        const char *file;
        const char *osname;   /* the device that names the function */
        const char *prefix;   /* what its vendor id must start with, or NULL */
        size_t ndevs;
    } cases[] = {
        {"nvml-4gpu.xml", "cuda0", "GPU-", 4},
        {"test-topo2.xml", "rsmi0", "d364", 1},
        {"drm-4gpu.xml", NULL, NULL, 4},
    };
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, i, c, nident;
    char path[1024];
    pmix_status_t rc;

    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        snprintf(path, sizeof(path), "%s/%s", dir, cases[c].file);
        if (0 != load_topo_file(path, &topo)) {
            fprintf(stderr, "FAIL: could not load %s\n", path);
            ++failures;
            continue;
        }
        rc = pmix_hwloc_get_devices(&topo, TESTHOST,
                                    PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_COPROC,
                                    NULL, &devs, &ndevs);
        ok(PMIX_SUCCESS == rc, "vendor: enumeration succeeds");
        ok(cases[c].ndevs == ndevs, "vendor: the expected number of GPUs");

        nident = 0;
        for (i = 0; i < ndevs; i++) {
            if (NULL != devs[i].vendor_id) {
                ++nident;
            }
        }
        if (NULL == cases[c].prefix) {
            ok(0 == nident, "vendor: no backend means no identity, not a failure");
        } else {
            ok(nident == ndevs, "vendor: every GPU carries a vendor identity");
            if (0 < ndevs) {
                ok(NULL != devs[0].dev.osname
                       && 0 == strcmp(devs[0].dev.osname, cases[c].osname),
                   "vendor: the function is named as expected");
                ok(NULL != devs[0].vendor_id
                       && 0 == strncmp(devs[0].vendor_id, cases[c].prefix,
                                       strlen(cases[c].prefix)),
                   "vendor: the identity is the vendor's own, in its own grammar");
            }
            /* two GPUs on one machine are never the same GPU */
            if (1 < ndevs) {
                ok(NULL != devs[0].vendor_id && NULL != devs[1].vendor_id
                       && 0 != strcmp(devs[0].vendor_id, devs[1].vendor_id),
                   "vendor: distinct devices carry distinct identities");
            }
        }
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
        ndevs = 0;
        free_topo(&topo);
    }
}

/* Load a fixture with each from[i] - which must occur exactly once -
 * replaced by to[i]. */
static int load_topo_edited(const char *path, const char **from, const char **to,
                            pmix_topology_t *topo)
{
    hwloc_topology_t t;
    char *buf = NULL, *hit, *nbuf;
    size_t flen, tlen, len;
    long sz;
    FILE *fp;
    int i;

    fp = fopen(path, "r");
    if (NULL == fp) {
        return -1;
    }
    if (0 != fseek(fp, 0, SEEK_END) || 0 > (sz = ftell(fp)) || 0 != fseek(fp, 0, SEEK_SET)) {
        fclose(fp);
        return -1;
    }
    buf = malloc((size_t) sz + 1);
    if (NULL == buf || (size_t) sz != fread(buf, 1, (size_t) sz, fp)) {
        fclose(fp);
        free(buf);
        return -1;
    }
    fclose(fp);
    buf[sz] = '\0';
    for (i = 0; NULL != from[i]; i++) {
        hit = strstr(buf, from[i]);
        if (NULL == hit || NULL != strstr(hit + 1, from[i])) {
            free(buf);
            return -1;
        }
        flen = strlen(from[i]);
        tlen = strlen(to[i]);
        len = strlen(buf) - flen + tlen;
        nbuf = malloc(len + 1);
        if (NULL == nbuf) {
            free(buf);
            return -1;
        }
        memcpy(nbuf, buf, (size_t) (hit - buf));
        memcpy(nbuf + (hit - buf), to[i], tlen);
        strcpy(nbuf + (hit - buf) + tlen, hit + flen);
        free(buf);
        buf = nbuf;
    }
    if (0 != hwloc_topology_init(&t)) {
        free(buf);
        return -1;
    }
    if (0 != hwloc_topology_set_xmlbuffer(t, buf, (int) strlen(buf) + 1)) {
        hwloc_topology_destroy(t);
        free(buf);
        return -1;
    }
    (void) hwloc_topology_set_io_types_filter(t, HWLOC_TYPE_FILTER_KEEP_IMPORTANT);
    (void) hwloc_topology_set_flags(t, HWLOC_TOPOLOGY_FLAG_INCLUDE_DISALLOWED);
    if (0 != hwloc_topology_load(t)) {
        hwloc_topology_destroy(t);
        free(buf);
        return -1;
    }
    free(buf);
    topo->source = strdup("hwloc");
    topo->topology = (void *) t;
    return 0;
}

/* Which of a node's GPUs ROCm selects for one ROCR_VISIBLE_DEVICES entry,
 * or -1 if the entry matches none and so ends the list - in which case the
 * process sees only the devices before it, and with one entry, none.
 *
 * This is ROCR's RvdFilter (amd_filter_device.cpp) for a single entry:
 * the entry is upper-cased; one beginning with 'G' must be 5 to 20
 * characters and a prefix of exactly one device's "GPU-%016llX" of its
 * unique id; anything else must parse whole with strtol(..., 0) as an
 * index into the devices. */
static int rocr_selects(const char *entry, const uint64_t *uids, int ngpus)
{
    char tok[64], dev[32], *end = NULL;
    size_t len, i;
    long idx;
    int n, hit = -1;

    len = strlen(entry);
    if (len >= sizeof(tok)) {
        return -1;
    }
    for (i = 0; i <= len; i++) {
        tok[i] = (char) toupper((unsigned char) entry[i]);
    }
    if ('G' == tok[0]) {
        if (len < 5 || len > 20) {
            return -1;
        }
        for (n = 0; n < ngpus; n++) {
            snprintf(dev, sizeof(dev), "GPU-%016" PRIX64, uids[n]);
            if (len <= strlen(dev) && 0 == strncmp(tok, dev, len)) {
                if (-1 != hit) {
                    return -1;
                }
                hit = n;
            }
        }
        return hit;
    }
    idx = strtol(tok, &end, 0);
    if ('\0' != *end || idx < 0 || idx >= ngpus) {
        return -1;
    }
    return (int) idx;
}

/* What names an AMD GPU to ROCm, and that it is not what hwloc records.
 *
 * hwloc writes an AMD GPU's unique id as bare hex through its RSMI path
 * (test-topo2, hwloc 2.3) and inside an AMD SMI UUID through its AMD SMI
 * path (mi350-bcm57608, hwloc 2.15).  ROCm selects by neither: each is
 * checked here against ROCm's own rule and selects no GPU at all, which is
 * what a process given it saw.  The selector is the id re-spelled, and
 * selects exactly its own GPU.
 *
 * The edited copy of the MI350 node covers the forms the fixtures do not:
 * an id with leading zeros, the "GPU-" spelling, an AMD SMI UUID with
 * bytes 7 and 6 set and no partition, and the cases that must be declined
 * - a partition other than the first, an id two GPUs share, a malformed
 * UUID and an id of zero.  The identity itself is never rewritten. */
static void test_amd_selector(const char *dir)
{
    static const char *from[] = {
        "000075a0-0000-1000-8000-000000000001", "000075a0-0000-1000-8000-000000000002",
        "000075a0-0000-1000-8000-000000000003", "000075a0-0000-1000-8000-000000000004",
        "000075a0-0000-1000-8000-000000000006", "000075a0-0000-1000-8000-000000000007",
        "000075a0-0000-1000-8000-000000000008", NULL};
    static const char *to[] = {
        "abc",                                  /* rsmi0: bare hex, leading zeros */
        "GPU-def",                              /* rsmi1: ROCm's own spelling */
        "25ff75a0-0000-1000-80d3-78d812345678", /* rsmi2: bytes 7, 6; no partition */
        "000175a0-0000-1000-8000-000000000004", /* rsmi3: the second partition */
        "000075a0-0000-1000-8000-000000000005", /* rsmi5: rsmi4's id */
        "000075a0-0000-2000-8000-000000000007", /* rsmi6: not version 1 */
        "000075a0-0000-1000-8000-000000000000", /* rsmi7: zero */
        NULL};
    static const char *want[8] = {"GPU-0000000000000ABC", "GPU-0000000000000DEF",
                                  "GPU-25D378D812345678", NULL, NULL, NULL, NULL, NULL};
    static const uint64_t edited[8] = {0xabc, 0xdef, 0x25d378d812345678ULL, 4, 5, 5, 7, 0};
    uint64_t uids[8];
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, i;
    char path[1024], want_sel[32];
    pmix_status_t rc;
    bool good;

    /* RSMI's form: the one AMD GPU of test-topo2 */
    snprintf(path, sizeof(path), "%s/test-topo2.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "amd selector: test-topo2.xml loads");
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "amd selector: test-topo2 has its one GPU");
    if (PMIX_SUCCESS == rc && 1 == ndevs) {
        uids[0] = 0xd364112172e626c1ULL;
        ok(NULL != devs[0].vendor_id && 0 == strcmp(devs[0].vendor_id, "d364112172e626c1"),
           "amd selector: the identity is hwloc's, unchanged");
        ok(-1 == rocr_selects(devs[0].vendor_id, uids, 1),
           "amd selector: ROCm selects no GPU by hwloc's RSMI form");
        ok(NULL != devs[0].selector && 0 == strcmp(devs[0].selector, "GPU-D364112172E626C1"),
           "amd selector: the RSMI form is re-spelled as ROCm's");
        ok(NULL != devs[0].selector && 0 == rocr_selects(devs[0].selector, uids, 1),
           "amd selector: and ROCm selects the GPU by it");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    free_topo(&topo);

    /* AMD SMI's form: the eight MI350s, ids 1 to 8 */
    snprintf(path, sizeof(path), "%s/mi350-bcm57608.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "amd selector: mi350-bcm57608.xml loads");
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 8 == ndevs, "amd selector: the MI350 node has eight GPUs");
    good = (PMIX_SUCCESS == rc && 8 == ndevs);
    for (i = 0; good && i < 8; i++) {
        uids[i] = i + 1;
    }
    for (i = 0; good && i < 8; i++) {
        snprintf(want_sel, sizeof(want_sel), "GPU-%016" PRIX64, uids[i]);
        good = (NULL != devs[i].vendor_id && -1 == rocr_selects(devs[i].vendor_id, uids, 8)
                && NULL != devs[i].selector && 0 == strcmp(devs[i].selector, want_sel)
                && (int) i == rocr_selects(devs[i].selector, uids, 8));
        if (!good) {
            fprintf(stderr, "      rsmi%d: identity %s, selector %s\n", (int) i,
                    (NULL == devs[i].vendor_id) ? "NULL" : devs[i].vendor_id,
                    (NULL == devs[i].selector) ? "NULL" : devs[i].selector);
        }
    }
    ok(good, "amd selector: each AMD SMI UUID selects nothing, and its re-spelling its own GPU");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    free_topo(&topo);

    /* the forms neither fixture has, and the ones to decline */
    if (0 != load_topo_edited(path, from, to, &topo)) {
        ok(false, "amd selector: the edited MI350 node loads");
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 8 == ndevs, "amd selector: the edited node has eight GPUs");
    for (i = 0; PMIX_SUCCESS == rc && i < ndevs && i < 8; i++) {
        if (NULL == want[i]) {
            good = (NULL == devs[i].selector);
        } else {
            good = (NULL != devs[i].selector && 0 == strcmp(devs[i].selector, want[i])
                    && (int) i == rocr_selects(devs[i].selector, edited, 3));
        }
        if (!good) {
            fprintf(stderr, "      edited rsmi%d: selector %s, wanted %s\n", (int) i,
                    (NULL == devs[i].selector) ? "NULL" : devs[i].selector,
                    (NULL == want[i]) ? "NULL" : want[i]);
        }
        ok(good, (NULL == want[i]) ? "amd selector: declined where the id names no one GPU"
                                   : "amd selector: re-spelled, and selects its GPU");
        ok(NULL != devs[i].vendor_id, "amd selector: the identity is still reported");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    free_topo(&topo);
}

/* What to write in the vendor's device-selection variable to name a
 * device to a process.
 *
 * For NVIDIA this is the identity again, because CUDA accepts it as hwloc
 * records it; AMD's is the identity re-spelled, which test_amd_selector
 * covers.  Intel's does not - ZE_AFFINITY_MASK takes Level Zero
 * ordinals - so the interesting cases are the two Intel fixtures, which
 * are the SAME four cards enumerated under the two device hierarchy
 * models:
 *
 *   - under COMPOSITE each card is one root device, so a card is one
 *     ordinal and the process gets it with its tiles as sub-devices.
 *   - under FLAT the card's two tiles are themselves root devices sharing
 *     the one PCI function, so the card is TWO ordinals.  Reporting only
 *     one of them would hand the process half the card it was assigned,
 *     which is the failure this fixture pair exists to catch: it does not
 *     error, it just quietly takes hardware away.
 *
 * In both files the four cards enumerate in bus order, so the ordinals
 * are also predictable - which is a property of these fixtures, not a
 * promise about Level Zero.
 */
static void test_device_selector(const char *dir)
{
    struct {
        const char *file;
        size_t ndevs;
        const char *sel[4];   /* NULL means "must have none" */
        const char *mode;     /* hierarchy, or NULL for "cannot tell" */
    } cases[] = {
        {"intel-4gpu.xml", 4, {"0", "1", "2", "3"}, "COMPOSITE"},
        {"intel-flat-4gpu.xml", 4, {"0,1", "2,3", "4,5", "6,7"}, "FLAT"},
        /* the identity vendors: selector and identity are one string */
        {"nvml-4gpu.xml", 4, {NULL, NULL, NULL, NULL}, NULL},
        /* no vendor backend at all: nothing to say, which is not a failure */
        {"drm-4gpu.xml", 4, {NULL, NULL, NULL, NULL}, NULL},
    };
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, i, c;
    char path[1024];
    char *mode = NULL;
    pmix_status_t rc;
    bool intel;

    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        snprintf(path, sizeof(path), "%s/%s", dir, cases[c].file);
        if (0 != load_topo_file(path, &topo)) {
            fprintf(stderr, "FAIL: could not load %s\n", path);
            ++failures;
            continue;
        }
        intel = (NULL != cases[c].sel[0]);
        rc = pmix_hwloc_get_devices(&topo, TESTHOST,
                                    PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_COPROC,
                                    NULL, &devs, &ndevs);
        ok(PMIX_SUCCESS == rc, "selector: enumeration succeeds");
        ok(cases[c].ndevs == ndevs, "selector: the expected number of GPUs");
        ok(ordered_by_busid(devs, ndevs), "selector: still in bus order");

        for (i = 0; i < ndevs && i < 4; i++) {
            if (intel) {
                ok(NULL != devs[i].selector
                       && 0 == strcmp(devs[i].selector, cases[c].sel[i]),
                   "selector: the card's own Level Zero ordinals");
                if (NULL != devs[i].selector
                    && 0 != strcmp(devs[i].selector, cases[c].sel[i])) {
                    fprintf(stderr, "      %s device %d: got %s, wanted %s\n",
                            cases[c].file, (int) i, devs[i].selector,
                            cases[c].sel[i]);
                }
                /* and it is NOT the identity: an ordinal says where the
                 * device sat in one enumeration, not which device it is */
                ok(NULL != devs[i].vendor_id
                       && 0 != strcmp(devs[i].vendor_id, devs[i].selector),
                   "selector: an ordinal is not an identity");
            } else if (NULL == devs[i].vendor_id) {
                ok(NULL == devs[i].selector,
                   "selector: nothing to say when there is no identity");
            } else {
                ok(NULL != devs[i].selector
                       && 0 == strcmp(devs[i].selector, devs[i].vendor_id),
                   "selector: the identity, where the variable takes one");
            }
        }
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
        ndevs = 0;

        /* the model those ordinals are relative to */
        rc = pmix_hwloc_levelzero_hierarchy(&topo, &mode);
        if (NULL == cases[c].mode) {
            ok(PMIX_ERR_TAKE_NEXT_OPTION == rc && NULL == mode,
               "hierarchy: no Level Zero devices, nothing to state");
        } else {
            ok(PMIX_SUCCESS == rc && NULL != mode
                   && 0 == strcmp(mode, cases[c].mode),
               "hierarchy: the model the ordinals were numbered under");
            if (PMIX_SUCCESS == rc && NULL != mode
                && 0 != strcmp(mode, cases[c].mode)) {
                fprintf(stderr, "      %s: got %s, wanted %s\n",
                        cases[c].file, mode, cases[c].mode);
            }
        }
        if (NULL != mode) {
            free(mode);
            mode = NULL;
        }
        free_topo(&topo);
    }
}

/* The open-time question every GPU component asks: does this node carry
 * this vendor's GPU?
 *
 * The point of the base-class form is that one vendor's GPUs do not agree
 * on a PCI subclass, so the exact-class form answers "no" on hardware
 * that is plainly there. The shipped fixtures happen to carry three
 * different subclasses within display class 0x03, which is the whole
 * argument in one table:
 *
 *   test-topo2   AMD Instinct   0x1002  0x0380
 *                a BMC's VGA    0x1a03  0x0300
 *   nvml-4gpu    NVIDIA H200    0x10de  0x0302
 *   intel-4gpu   Intel Max      0x8086  0x0380
 */
static void test_vendor_check(const char *dir)
{
    struct {
        const char *file;
        unsigned short vendor;
        uint16_t class;        /* the exact-class question */
        bool exact;            /* ...and its right answer */
    } cases[] = {
        /* the case that motivated the base-class form: an AMD GPU that a
         * check for "3D controller" would have missed */
        {"test-topo2.xml", 0x1002, 0x0302, false},
        {"nvml-4gpu.xml", 0x10de, 0x0302, true},
        {"intel-4gpu.xml", 0x8086, 0x0380, true},
        /* NVIDIA's id against a machine that has no NVIDIA card: both
         * forms must say no, or the broader one is just always true */
        {"test-topo2.xml", 0x10de, 0x0302, false},
    };
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    char path[1024];
    pmix_status_t rc;
    size_t c;
    bool nvidia_absent;

    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        snprintf(path, sizeof(path), "%s/%s", dir, cases[c].file);
        if (0 != load_topo_file(path, &topo)) {
            fprintf(stderr, "FAIL: could not load %s\n", path);
            ++failures;
            continue;
        }
        nvidia_absent = (0x10de == cases[c].vendor
                         && 0 == strcmp(cases[c].file, "test-topo2.xml"));

        rc = pmix_hwloc_check_vendor(&topo, cases[c].vendor, cases[c].class);
        ok((PMIX_SUCCESS == rc) == cases[c].exact,
           "vendor check: the exact class/subclass answer");

        rc = pmix_hwloc_check_vendor_baseclass(&topo, cases[c].vendor, 0x03);
        if (nvidia_absent) {
            ok(PMIX_ERR_NOT_AVAILABLE == rc,
               "vendor check: a vendor that is not here is still not here");
        } else {
            ok(PMIX_SUCCESS == rc,
               "vendor check: the vendor's GPU is found whatever its subclass");
        }
        free_topo(&topo);
    }

    /* Two non-answers the callers rely on being distinct from "no". A
     * component that cannot tell must decline rather than report absent
     * hardware, since "absent" is a claim about the node. */
    snprintf(path, sizeof(path), "%s/nvml-4gpu.xml", dir);
    if (0 == load_topo_file(path, &topo)) {
        /* whatever a topology names as its source, it is hwloc's */
        free(topo.source);
        topo.source = strdup("not-hwloc");
        rc = pmix_hwloc_check_vendor_baseclass(&topo, 0x10de, 0x03);
        ok(PMIX_SUCCESS == rc,
           "vendor check: a topology naming another source is hwloc's");
        free_topo(&topo);
    } else {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
    }
    {
        /* except the library's flat form, which holds XML, not a topology;
         * the check never reaches the pointer */
        pmix_topology_t flat;

        flat.source = (char *) PMIX_HWLOC_FLAT_SOURCE;
        flat.topology = (void *) "<topology/>";
        rc = pmix_hwloc_check_vendor_baseclass(&flat, 0x10de, 0x03);
        ok(PMIX_ERR_TAKE_NEXT_OPTION == rc,
           "vendor check: the flat form cannot answer");
    }
    rc = pmix_hwloc_check_vendor_baseclass(NULL, 0x10de, 0x03);
    ok(PMIX_ERR_BAD_PARAM == rc, "vendor check: no topology at all is a bad param");
}

/* An OS device with no name.
 *
 * hwloc's XML importer accepts one, and a topology reaches this layer from
 * wherever its XML came from - the local server's export, another node's,
 * an unpacked PMIX_TOPO off the wire - so a nameless OS device is
 * caller-supplied data, not a shape discovery could produce.  The name is
 * what the enumerator reports as osname and what a GPU's or block device's
 * uuid is built from, and both used to be taken from it without a check.
 *
 * The fixture puts the nameless OpenFabrics device AHEAD of the named
 * "hfi1_0" on one PCI function - osdev_preferred() has no reason to trade
 * an incumbent OpenFabrics device for another, so the nameless one wins the
 * right to name the function - and gives a second function a nameless
 * network device with no sibling at all.  Both carry the info attributes
 * their uuids are built from, so neither is dropped for being unnameable in
 * the uuid sense.  Against the unscreened code this test does not fail, it
 * segfaults in strdup(NULL). */
static void test_unnamed_osdev(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0;
    char path[1024];
    pmix_status_t rc;

    snprintf(path, sizeof(path), "%s/unnamed-osdev.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
        return;
    }

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN,
                                NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc, "unnamed osdev: enumeration completes");
    ok(1 == ndevs, "unnamed osdev: only the device we can name is reported");
    if (1 == ndevs) {
        ok(NULL != devs[0].dev.osname
           && 0 == strcmp(devs[0].dev.osname, "hfi1_0"),
           "unnamed osdev: the named sibling still names its function");
        ok(NULL != devs[0].dev.uuid, "unnamed osdev: the reported device has a uuid");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ndevs = 0;

    /* the same walk again, this time asking for the device by name: the
     * candidate-naming path reads osdev->name too */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN,
                                "hfi1_0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs,
       "unnamed osdev: asking by name finds the named device");
    pmix_hwloc_release_devices(devs, ndevs);

    free_topo(&topo);
}

/* test/topologies/multi-rc.xml is a node with two packages, two PCIe root
 * complexes on each, and under each root complex a switch holding one GPU
 * and two NICs - the shape of a current GPU cloud instance.  The first root
 * complex also carries an HCA directly on a second root port.
 *
 * It also carries every shape of OpenFabrics GUID hwloc can report: both
 * set, neither present (rdmap16s0), both all-zero (rdmap17s0 - which is
 * what real EFA devices report), and a NodeGUID without a SysImageGUID
 * (mlx5_0, which shares its PCI function with the IPoIB interface ib0). */
static int load_multi_rc(const char *dir, pmix_topology_t *topo)
{
    char path[1024];

    snprintf(path, sizeof(path), "%s/multi-rc.xml", dir);
    if (0 != load_topo_file(path, topo)) {
        fprintf(stderr, "FAIL: could not load %s\n", path);
        ++failures;
        return -1;
    }
    return 0;
}

/* A fabric device is reported, under a uuid of its own, whatever its GUIDs
 * say. */
static void test_fabric_uuids(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, i, j;
    char expect[256], lnguid[20], lsguid[20];
    const char *nguid;
    bool distinct;
    pmix_status_t rc;

    if (0 != load_multi_rc(dir, &topo)) {
        return;
    }

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_OPENFABRICS, NULL,
                                &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 9 == ndevs,
       "fabric uuid: every fabric device is enumerated, GUIDs or not");
    distinct = true;
    for (i = 0; i < ndevs; i++) {
        for (j = i + 1; j < ndevs; j++) {
            if (0 == strcmp(devs[i].dev.uuid, devs[j].dev.uuid)) {
                distinct = false;
            }
        }
        if (0 == strcmp(devs[i].dev.osname, "rdmap16s0")
            || 0 == strcmp(devs[i].dev.osname, "mlx5_0")) {
            snprintf(expect, sizeof(expect), "fab://%s::%s", TESTHOST, devs[i].dev.osname);
            ok(0 == strcmp(devs[i].dev.uuid, expect),
               "fabric uuid: a device missing a GUID is named by node and osname");
        } else if (0 == strcmp(devs[i].dev.osname, "rdmap17s0")) {
            snprintf(expect, sizeof(expect),
                     "fab://0000:0000:0000:0000::0000:0000:0000:0000::%s::rdmap17s0", TESTHOST);
            ok(0 == strcmp(devs[i].dev.uuid, expect),
               "fabric uuid: a zero-GUID device keeps the GUID form, made unique");
        } else if (0 == strcmp(devs[i].dev.osname, "rdmap32s0")) {
            ok(0 == strcmp(devs[i].dev.uuid,
                           "fab://0e1a:2b3c:0000:0020::0e1a:2b3c:0000:0020"),
               "fabric uuid: a device with GUIDs keeps the GUID form");
        }
    }
    ok(distinct, "fabric uuid: no two fabric devices share a uuid");

    /* Consumers already in the field match a fabric device by pulling the
     * GUIDs back out of its uuid - Open MPI's OFI provider selection does
     * exactly this sscanf and compares the first field with the NodeGUID
     * hwloc reports.  Making the zero-GUID uuid unique must not stop that
     * match, or every EFA device silently loses its distance. */
    for (i = 0; i < ndevs; i++) {
        if (0 == strcmp(devs[i].dev.osname, "rdmap17s0")) {
            nguid = "0000:0000:0000:0000";
        } else if (0 == strcmp(devs[i].dev.osname, "rdmap32s0")) {
            nguid = "0e1a:2b3c:0000:0020";
        } else {
            continue;
        }
        ok(2 == sscanf(devs[i].dev.uuid, "fab://%19s::%19s", lnguid, lsguid)
           && 0 == strcasecmp(lnguid, nguid),
           "fabric uuid: a device with GUIDs still parses to its NodeGUID");
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;

    /* the HCA's function is found by either of its names - which it was
     * not while its fabric device, lacking a SysImageGUID, was refused a
     * uuid and took the whole function with it */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST,
                                PMIX_DEVTYPE_OPENFABRICS | PMIX_DEVTYPE_NETWORK,
                                "ib0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].dev.osname, "ib0"),
       "fabric uuid: the HCA answers to its interface name");
    pmix_hwloc_release_devices(devs, ndevs);

    free_topo(&topo);
}

/* look a device up by osname in a distance array */
static const pmix_device_distance_t *find_dist(const pmix_device_distance_t *d, size_t n,
                                               const char *osname)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (NULL != d[i].osname && 0 == strcmp(d[i].osname, osname)) {
            return &d[i];
        }
    }
    return NULL;
}

/* bind to the whole of package 0 */
static void package0_cpuset(pmix_topology_t *topo, pmix_cpuset_t *cpuset)
{
    hwloc_topology_t t = (hwloc_topology_t) topo->topology;

    cpuset->source = strdup("hwloc");
    cpuset->bitmap = hwloc_bitmap_dup(hwloc_get_obj_by_type(t, HWLOC_OBJ_PACKAGE, 0)->cpuset);
}

/* PMIX_DEVICE_ID may be given more than once, and each device it names is
 * reported - once, however many of its names were used. */
static void test_named_devices(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_device_distance_t *dist = NULL;
    pmix_cpuset_t cpuset = PMIX_CPUSET_STATIC_INIT;
    pmix_info_t info[2];
    size_t ndist = 0;
    pmix_status_t rc;

    if (0 != load_multi_rc(dir, &topo)) {
        return;
    }
    package0_cpuset(&topo, &cpuset);

    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_ID, "rdmap32s0", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_ID, "rdmap48s0", PMIX_STRING);
    rc = pmix_hwloc_compute_distances(&topo, &cpuset, info, 2, &dist, &ndist);
    ok(PMIX_SUCCESS == rc && 2 == ndist
       && NULL != find_dist(dist, ndist, "rdmap32s0")
       && NULL != find_dist(dist, ndist, "rdmap48s0"),
       "named devices: naming two devices reports both");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
        dist = NULL;
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_ID, "mlx5_0", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_ID, "ib0", PMIX_STRING);
    rc = pmix_hwloc_compute_distances(&topo, &cpuset, info, 2, &dist, &ndist);
    ok(PMIX_SUCCESS == rc && 1 == ndist,
       "named devices: two names for one device report it once");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    hwloc_bitmap_free(cpuset.bitmap);
    free(cpuset.source);
    free_topo(&topo);
}

/* A device's min or max distance by osname, or a value above any real
 * distance when the device is missing - so a comparison involving a device
 * that should be there fails instead of crashing the test. */
static unsigned dmin(const pmix_device_distance_t *d, size_t n, const char *osname)
{
    const pmix_device_distance_t *p = find_dist(d, n, osname);

    if (NULL == p) {
        fprintf(stderr, "    (no distance reported for %s)\n", osname);
        return UINT32_MAX;
    }
    return p->mindist;
}

static unsigned dmax(const pmix_device_distance_t *d, size_t n, const char *osname)
{
    const pmix_device_distance_t *p = find_dist(d, n, osname);

    return (NULL == p) ? UINT32_MAX : p->maxdist;
}

/* distance from "origin" to every OpenFabrics device, measured device to
 * device - no cpuset at all */
static pmix_status_t dist_from(pmix_topology_t *topo, const char *origin,
                               pmix_device_distance_t **dist, size_t *ndist)
{
    pmix_info_t info[2];
    pmix_device_type_t type = PMIX_DEVTYPE_OPENFABRICS;
    pmix_status_t rc;

    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_DIST_ORIGIN, origin, PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_TYPE, &type, PMIX_DEVTYPE);
    rc = pmix_hwloc_compute_distances(topo, NULL, info, 2, dist, ndist);
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);
    return rc;
}

/* From the CPU tree's point of view every NIC on a package is the same
 * distance away - they all report the package as their locality - so a
 * process-relative distance cannot say which NICs share a root complex with
 * a GPU.  That is the question a GPU-driven transfer needs answered, and it
 * can only be answered by measuring from the GPU. */
static void test_device_distances(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    pmix_device_distance_t *dist = NULL, *d2 = NULL;
    const pmix_device_distance_t *p, *q;
    pmix_cpuset_t cpuset = PMIX_CPUSET_STATIC_INIT;
    pmix_info_t info[1];
    pmix_device_type_t type;
    size_t ndevs = 0, ndist = 0, n2 = 0, i, j;
    const char *gpus[] = {"cuda0", "cuda1", "cuda2", "cuda3"};
    const char *near[][2] = {{"rdmap16s0", "rdmap17s0"}, {"rdmap32s0", "rdmap33s0"},
                             {"rdmap48s0", "rdmap49s0"}, {"rdmap64s0", "rdmap65s0"}};
    const char *spellings[] = {"0000:13:00.0", "GPU-00000000-1111-2222-3333-444444444444"};
    const char *busids[] = {"00000000:13:00.0", "0:13:0.0"};
    const char *notbusids[] = {"0000:13:00.1", "13:00.0", "000000000:13:00.0",
                               "0x0:13:00.0", "0000:13:00.0x", "0000:013:00.0"};
    const char *p0nics[] = {"rdmap16s0", "rdmap17s0", "mlx5_0", "rdmap32s0", "rdmap33s0"};
    const char *p1nics[] = {"rdmap48s0", "rdmap49s0", "rdmap64s0", "rdmap65s0"};
    bool good;
    pmix_status_t rc;

    if (0 != load_multi_rc(dir, &topo)) {
        return;
    }

    /* --- a device answers to the names its own software knows it by --- */
    for (i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, spellings[i],
                                    &devs, &ndevs);
        ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].dev.osname, "cuda0"),
           "device distance: a GPU is found by its PCI bus id and by its vendor uuid");
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* --- a bus id is compared by value, not as text ---
     * nvidia-smi prints the domain eight digits wide where lspci -D and
     * hwloc print four, and either way it is the same function.  Matching
     * the string as text found nothing for a bus id copied from
     * nvidia-smi. */
    for (i = 0; i < sizeof(busids) / sizeof(busids[0]); i++) {
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, busids[i],
                                    &devs, &ndevs);
        if (PMIX_SUCCESS != rc || 1 != ndevs) {
            fprintf(stderr, "  bus id \"%s\": rc %d, %u devices\n", busids[i], rc,
                    (unsigned) ndevs);
        }
        ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].dev.osname, "cuda0"),
           "device distance: a bus id with any domain width names the GPU");
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }
    /* ...but only a well-formed bus id of that function: another function,
     * a missing domain, an over-wide field, a "0x" and a trailing suffix
     * name nothing */
    for (i = 0; i < sizeof(notbusids) / sizeof(notbusids[0]); i++) {
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, notbusids[i],
                                    &devs, &ndevs);
        if (PMIX_SUCCESS != rc || 0 != ndevs) {
            fprintf(stderr, "  \"%s\": rc %d, %u devices\n", notbusids[i], rc,
                    (unsigned) ndevs);
        }
        ok(PMIX_SUCCESS == rc && 0 == ndevs,
           "device distance: a malformed or different bus id names nothing");
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* --- device to device --- */
    for (i = 0; i < 4; i++) {
        rc = dist_from(&topo, gpus[i], &dist, &ndist);
        ok(PMIX_SUCCESS == rc && 9 == ndist, "device distance: distances from a GPU computed");
        if (PMIX_SUCCESS != rc) {
            continue;
        }
        /* the two NICs under the GPU's own switch, and nothing else, are
         * the nearest */
        p = find_dist(dist, ndist, near[i][0]);
        q = find_dist(dist, ndist, near[i][1]);
        good = (NULL != p && NULL != q && p->mindist == q->mindist);
        for (j = 0; good && j < ndist; j++) {
            if (dist[j].mindist != dist[j].maxdist) {
                good = false;
            }
            if (&dist[j] != p && &dist[j] != q && dist[j].mindist <= p->mindist) {
                good = false;
            }
        }
        ok(good, "device distance: the NICs sharing a GPU's switch are its nearest, alone");
        PMIx_Device_distance_free(dist, ndist);
        dist = NULL;
    }

    /* the ordering beyond the nearest: same root complex, then same
     * package, then the other package */
    rc = dist_from(&topo, "cuda0", &dist, &ndist);
    if (PMIX_SUCCESS == rc) {
        ok(dmin(dist, ndist, "rdmap16s0") < dmin(dist, ndist, "mlx5_0")
           && dmin(dist, ndist, "mlx5_0") < dmin(dist, ndist, "rdmap32s0")
           && dmin(dist, ndist, "rdmap32s0") < dmin(dist, ndist, "rdmap48s0"),
           "device distance: switch < root complex < package < machine, from a GPU");

        /* the origin may be named any way a device can be */
        for (i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
            rc = dist_from(&topo, spellings[i], &d2, &n2);
            good = (PMIX_SUCCESS == rc && n2 == ndist);
            for (j = 0; good && j < ndist; j++) {
                p = find_dist(d2, n2, dist[j].osname);
                good = (NULL != p && p->mindist == dist[j].mindist);
            }
            ok(good, "device distance: the origin by bus id or vendor uuid measures the same");
            if (NULL != d2) {
                PMIx_Device_distance_free(d2, n2);
                d2 = NULL;
            }
        }
        PMIx_Device_distance_free(dist, ndist);
        dist = NULL;
    }

    rc = dist_from(&topo, "no-such-device", &dist, &ndist);
    ok(PMIX_ERR_NOT_FOUND == rc && NULL == dist && 0 == ndist,
       "device distance: an origin that names nothing is NOT_FOUND");

    type = 7;
    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_DIST_ORIGIN, &type, PMIX_UINT64);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 1, &dist, &ndist);
    ok(PMIX_ERR_BAD_PARAM == rc, "device distance: an origin that is not a string is refused");
    PMIX_INFO_DESTRUCT(&info[0]);

    /* without an origin, a cpuset is still required */
    rc = pmix_hwloc_compute_distances(&topo, NULL, NULL, 0, &dist, &ndist);
    ok(PMIX_ERR_BAD_PARAM == rc, "device distance: no origin and no cpuset is refused");

    /* --- process to device --- */
    package0_cpuset(&topo, &cpuset);
    type = PMIX_DEVTYPE_OPENFABRICS;
    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_TYPE, &type, PMIX_DEVTYPE);
    rc = pmix_hwloc_compute_distances(&topo, &cpuset, info, 1, &dist, &ndist);
    PMIX_INFO_DESTRUCT(&info[0]);
    ok(PMIX_SUCCESS == rc && 9 == ndist, "device distance: distances from package 0 computed");
    if (PMIX_SUCCESS == rc) {
        /* the CPU tree still decides first: every NIC on our package is
         * nearer than any on the other */
        good = true;
        for (i = 0; i < sizeof(p0nics) / sizeof(p0nics[0]); i++) {
            for (j = 0; j < sizeof(p1nics) / sizeof(p1nics[0]); j++) {
                if (dmax(dist, ndist, p0nics[i]) >= dmin(dist, ndist, p1nics[j])) {
                    good = false;
                }
            }
        }
        ok(good, "device distance: every NIC on the bound package is nearer than any off it");
        /* and the PCI tree breaks the tie the CPU tree leaves: an HCA on a
         * root port is nearer than NICs behind a switch */
        ok(dmin(dist, ndist, "mlx5_0") < dmin(dist, ndist, "rdmap16s0"),
           "device distance: PCIe depth breaks a tie the CPU tree cannot");
        /* but it cannot see root complexes - from a CPU, one switch-deep
         * NIC is as near as another.  This is what a GPU origin is for. */
        ok(dmin(dist, ndist, "rdmap16s0") == dmin(dist, ndist, "rdmap32s0"),
           "device distance: from a CPU, equal-depth NICs on two root complexes tie");
        PMIx_Device_distance_free(dist, ndist);
    }

    hwloc_bitmap_free(cpuset.bitmap);
    free(cpuset.source);
    free_topo(&topo);
}

/* A Slingshot NIC is named by its CXI device, not its interface.
 *
 * hwloc 2.14 reports a Cassini function twice, as "hsn0" and "cxi0", both
 * network devices with the subtype "Slingshot".  rdma-fabrics.xml lists the
 * interface first, so the iteration order alone would pick it - and the CXI
 * provider refuses any name that is not cxiN.  Its second Cassini function
 * has no CXI device, which is how an older hwloc reports one, and must
 * still be named by what it has. */
static void test_slingshot_names(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, n;
    const char *f41 = NULL, *f42 = NULL, *bnxt = NULL;
    char path[1024];
    pmix_status_t rc;

    snprintf(path, sizeof(path), "%s/rdma-fabrics.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "slingshot: rdma-fabrics.xml loads");
        return;
    }

    rc = pmix_hwloc_get_devices(&topo, TESTHOST,
                                PMIX_DEVTYPE_NETWORK | PMIX_DEVTYPE_OPENFABRICS,
                                NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 11 == ndevs, "slingshot: one device per network function");
    for (n = 0; n < ndevs; n++) {
        if (NULL == devs[n].busid) {
            continue;
        }
        if (0 == strcmp(devs[n].busid, "0000:41:00.0")) {
            f41 = devs[n].selector;
        } else if (0 == strcmp(devs[n].busid, "0000:42:00.0")) {
            f42 = devs[n].selector;
        } else if (0 == strcmp(devs[n].busid, "0000:11:00.0")) {
            bnxt = devs[n].selector;
        }
    }
    ok(NULL != f41 && 0 == strcmp(f41, "cxi0"),
       "slingshot: the CXI device names the function, not the interface");
    ok(NULL != f42 && 0 == strcmp(f42, "hsn1"),
       "slingshot: a function with no CXI device keeps its interface name");
    /* and the OpenFabrics rule still holds beside it */
    ok(NULL != bnxt && 0 == strcmp(bnxt, "bnxt_re1"),
       "slingshot: a RoCE function is still named by its OpenFabrics device");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;

    /* the name the caller used still wins: asking for hsn0 is answered
     * with hsn0, not silently with its sibling */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK,
                                "hsn0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && NULL != devs[0].dev.osname
       && 0 == strcmp(devs[0].dev.osname, "hsn0"),
       "slingshot: a device asked for by its interface name is reported by it");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
    }

    free_topo(&topo);
}

/* A 3D controller is a GPU even when hwloc found no OS device on it.
 *
 * slingshot.xml is a real HPE Cray EX235n node taken by hwloc 2.10.0
 * without the NVIDIA backend: its four A100s (PCI 10de:20b0, class 0x302)
 * are PCI functions with no OS device at all - no cudaN, no nvmlN, no
 * render node.  They are GPUs, and a placement against them has to be
 * refused because they cannot be named to CUDA, not because there are
 * none.  So they are reported, named by bus id, with no vendor identity.
 *
 * nvml-4gpu.xml carries the other half: a BMC display adapter, class 0x300
 * with no OS device, which is still not a GPU. */
static void test_3d_controllers(const char *dir)
{
    static const char *busids[] = {"0000:03:00.0", "0000:41:00.0", "0000:82:00.0", "0000:c1:00.0"};
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_cpuset_t cpuset = PMIX_CPUSET_STATIC_INIT;
    pmix_device_distance_t *dist = NULL;
    pmix_hwloc_device_t *devs = NULL;
    pmix_device_type_t gtype = PMIX_DEVTYPE_GPU;
    pmix_info_t info;
    size_t ndevs = 0, ndist = 0, n, ngpu;
    char path[1024], uuid[128];
    pmix_status_t rc;
    bool good;

    snprintf(path, sizeof(path), "%s/slingshot.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "3d: slingshot.xml loads");
        return;
    }

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 4 == ndevs, "3d: four GPUs with no OS device are found");
    good = (PMIX_SUCCESS == rc && 4 == ndevs);
    for (n = 0; good && n < ndevs; n++) {
        snprintf(uuid, sizeof(uuid), "gpu://%s::%s", TESTHOST, busids[n]);
        good = (NULL != devs[n].busid && 0 == strcmp(devs[n].busid, busids[n])
                && NULL != devs[n].dev.osname && 0 == strcmp(devs[n].dev.osname, busids[n])
                && NULL != devs[n].dev.uuid && 0 == strcmp(devs[n].dev.uuid, uuid)
                && PMIX_DEVTYPE_GPU == devs[n].dev.type
                && NULL == devs[n].vendor_id && NULL == devs[n].vendor
                && NULL == devs[n].selector
                && 0x10de == devs[n].pci_vendor && 0x0302 == devs[n].pci_class
                && NULL != devs[n].locality && NULL != devs[n].locality->cpuset
                && NULL != devs[n].obj && HWLOC_OBJ_PCI_DEVICE == devs[n].obj->type);
    }
    ok(good, "3d: each is named by its bus id, in the GPU uuid grammar, in bus order");
    good = (PMIX_SUCCESS == rc && 4 == ndevs);
    for (n = 0; good && n < ndevs; n++) {
        good = (NULL == devs[n].vendor_id && NULL == devs[n].selector);
    }
    ok(good, "3d: none carries a vendor identity or a selector");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* named by bus id, and by the uuid reported for it */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, "0000:41:00.0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].busid, "0000:41:00.0"),
       "3d: a GPU is found by its bus id");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }
    snprintf(uuid, sizeof(uuid), "gpu://%s::0000:c1:00.0", TESTHOST);
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, uuid, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].busid, "0000:c1:00.0"),
       "3d: a GPU is found by its uuid");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* asking for network devices does not drag them in */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK, NULL, &devs, &ndevs);
    good = (PMIX_SUCCESS == rc && 5 == ndevs);
    for (n = 0; good && n < ndevs; n++) {
        good = (PMIX_DEVTYPE_NETWORK == devs[n].dev.type);
    }
    ok(good, "3d: a network enumeration reports the five interfaces and no GPU");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* PMIX_DEVICE_DISTANCES reports them too, under the same names: the
     * enumeration and the distances are the same answer */
    package0_cpuset(&topo, &cpuset);
    PMIX_INFO_LOAD(&info, PMIX_DEVICE_TYPE, &gtype, PMIX_DEVTYPE);
    rc = pmix_hwloc_compute_distances(&topo, &cpuset, &info, 1, &dist, &ndist);
    for (n = 0, ngpu = 0; n < 4; n++) {
        if (NULL != find_dist(dist, ndist, busids[n])) {
            ++ngpu;
        }
    }
    ok(PMIX_SUCCESS == rc && 4 == ndist && 4 == ngpu,
       "3d: device distances report the same four GPUs by the same names");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
        dist = NULL;
    }
    PMIX_INFO_DESTRUCT(&info);
    hwloc_bitmap_free(cpuset.bitmap);
    free(cpuset.source);
    free_topo(&topo);

    /* the display decoy is still a decoy */
    snprintf(path, sizeof(path), "%s/nvml-4gpu.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "3d: nvml-4gpu.xml loads");
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    good = (PMIX_SUCCESS == rc && 4 == ndevs);
    for (n = 0; good && n < ndevs; n++) {
        good = (NULL != devs[n].busid && 0 != strcmp(devs[n].busid, "0000:53:00.0"));
    }
    ok(good, "3d: a VGA adapter with no OS device is still not a GPU");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
    }
    free_topo(&topo);
}

/* Is this a fabric uuid in the GUID form whose SysImageGUID is all zeros -
 * "fab://<NodeGUID>::0000:0000:0000:0000" and nothing after it?  Returns
 * the NodeGUID through "nguid". */
static bool zero_sysimage_uuid(const char *uuid, char *nguid)
{
    char sguid[20], rest[8];

    if (NULL == uuid) {
        return false;
    }
    if (2 != sscanf(uuid, "fab://%19[0-9a-fA-F:]::%19[0-9a-fA-F:]%7s", nguid, sguid, rest)) {
        return false;
    }
    return (0 == strcmp(sguid, "0000:0000:0000:0000"));
}

/* An AWS p5en.48xlarge, read by hwloc 2.7.0 with the OpenCL backend.
 *
 * Its eight H200s (10de:2335, class 0x302) carry one OS device each, the
 * OpenCL device - no CUDA, no NVML, no render node - so each is named by
 * it, and none has a vendor identity or anything to write in
 * CUDA_VISIBLE_DEVICES.  Beside them sits Amazon's own display adapter
 * (1d0f:1111, class 0x300, no OS device), which is not a GPU.
 *
 * Its sixteen EFA devices report a NodeGUID and an all-zero
 * SysImageGUID, which is what EFA does on current kernels; an older one
 * reports both as zeros, and that shape is multi-rc's.  The NodeGUID is
 * unique to the device, so the uuid keeps the plain GUID form and stays
 * unique without the node and name appended.  The sixteen ENA interfaces
 * from the same vendor are plain network devices. */
static void test_aws_p5en(const char *dir)
{
    static const char *gpus[] = {"0000:59:00.0", "0000:5a:00.0", "0000:72:00.0", "0000:73:00.0",
                                 "0000:8b:00.0", "0000:8c:00.0", "0000:a4:00.0", "0000:a5:00.0"};
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, n, m, nena = 0, nefa = 0;
    char path[1024], name[32], uuid[128], nguid[16][20];
    pmix_status_t rc;
    bool good, distinct;

    snprintf(path, sizeof(path), "%s/aws-p5en.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "p5en: aws-p5en.xml loads");
        return;
    }

    /* what the components' open-time checks see */
    ok(PMIX_SUCCESS == pmix_hwloc_check_vendor_baseclass(&topo, 0x10de, 0x03),
       "p5en: pgpu/nvd has NVIDIA GPUs to open on");
    ok(PMIX_ERR_NOT_AVAILABLE == pmix_hwloc_check_vendor_baseclass(&topo, 0x1002, 0x03),
       "p5en: pgpu/amd does not");
    ok(PMIX_ERR_NOT_AVAILABLE == pmix_hwloc_check_vendor(&topo, 0x15b3, 0x0207),
       "p5en: there is no InfiniBand HCA for pnet/nvd");

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    good = (PMIX_SUCCESS == rc && 8 == ndevs);
    ok(good, "p5en: eight GPUs are found, and the display adapter is not one");
    for (n = 0; good && n < ndevs; n++) {
        snprintf(name, sizeof(name), "opencl0d%u", (unsigned) n);
        snprintf(uuid, sizeof(uuid), "gpu://%s::%s", TESTHOST, name);
        good = (NULL != devs[n].busid && 0 == strcmp(devs[n].busid, gpus[n])
                && NULL != devs[n].dev.osname && 0 == strcmp(devs[n].dev.osname, name)
                && NULL != devs[n].dev.uuid && 0 == strcmp(devs[n].dev.uuid, uuid)
                && 0 != (devs[n].dev.type & (PMIX_DEVTYPE_GPU | PMIX_DEVTYPE_COPROC))
                && 0x10de == devs[n].pci_vendor && 0x0302 == devs[n].pci_class
                && NULL != devs[n].locality);
        if (!good) {
            fprintf(stderr, "      p5en gpu %u: %s %s %s\n", (unsigned) n,
                    (NULL == devs[n].busid) ? "-" : devs[n].busid,
                    (NULL == devs[n].dev.osname) ? "-" : devs[n].dev.osname,
                    (NULL == devs[n].dev.uuid) ? "-" : devs[n].dev.uuid);
        }
    }
    ok(good, "p5en: each GPU is named by its OpenCL device, in bus order");
    good = (PMIX_SUCCESS == rc && 8 == ndevs);
    for (n = 0; good && n < ndevs; n++) {
        good = (NULL == devs[n].vendor_id && NULL == devs[n].vendor && NULL == devs[n].selector);
    }
    ok(good, "p5en: an OpenCL device carries no vendor identity and no selector");
    good = (PMIX_SUCCESS == rc);
    for (n = 0; good && n < ndevs; n++) {
        good = (NULL != devs[n].busid && 0 != strcmp(devs[n].busid, "0000:00:03.0"));
    }
    ok(good, "p5en: Amazon's display adapter is not counted as a GPU");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* a GPU known only to OpenCL still answers to its bus id */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, "0000:73:00.0", &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].dev.osname, "opencl0d3"),
       "p5en: a GPU is found by its bus id");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK | PMIX_DEVTYPE_OPENFABRICS,
                                NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 32 == ndevs, "p5en: one device per network function");
    good = (PMIX_SUCCESS == rc);
    distinct = true;
    for (n = 0; good && n < ndevs; n++) {
        good = (0x1d0f == devs[n].pci_vendor && 0x0200 == devs[n].pci_class
                && NULL != devs[n].selector && NULL != devs[n].dev.osname
                && 0 == strcmp(devs[n].selector, devs[n].dev.osname));
        if (!good) {
            break;
        }
        if (PMIX_DEVTYPE_NETWORK == devs[n].dev.type) {
            ++nena;
            good = (0 == strncmp(devs[n].dev.osname, "enp", 3));
        } else if (PMIX_DEVTYPE_OPENFABRICS == devs[n].dev.type && nefa < 16) {
            good = (0 == strncmp(devs[n].dev.osname, "rdmap", 5)
                    && zero_sysimage_uuid(devs[n].dev.uuid, nguid[nefa]));
            for (m = 0; good && m < nefa; m++) {
                if (0 == strcmp(nguid[m], nguid[nefa])) {
                    distinct = false;
                }
            }
            ++nefa;
        } else {
            good = false;
        }
    }
    ok(good && 16 == nena && 16 == nefa,
       "p5en: sixteen ENA interfaces and sixteen EFA devices, each named by its own name");
    ok(good && distinct,
       "p5en: an EFA device with a NodeGUID keeps the plain GUID form, and it is unique");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
    }
    free_topo(&topo);
}

/* An AWS p6-b200.48xlarge, read by hwloc 2.4.1 without the NVIDIA backend.
 *
 * It carries two fabrics from two vendors on one node: eight EFA devices,
 * and two ConnectX-7 InfiniBand ports (15b3:1021, class 0x207) whose verbs
 * devices have rdma-core's PCI-path names (ibp115s0f0).  So pnet/efa and
 * pnet/nvd both open, and each must be able to pick its own NICs out of
 * one enumeration by PCI vendor and class.  Its eight B200s (10de:2901,
 * class 0x302) have no OS device at all and are named by bus id. */
static void test_aws_p6_b200(const char *dir)
{
    static const char *ib[] = {"ibp115s0f0", "ibp116s0f0"};
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, n, nena = 0, nefa = 0, nib = 0;
    char path[1024], nguid[20], sguid[2][20], lnguid[2][20];
    pmix_status_t rc;
    bool good;

    snprintf(path, sizeof(path), "%s/aws-p6-b200.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "p6-b200: aws-p6-b200.xml loads");
        return;
    }

    ok(PMIX_SUCCESS == pmix_hwloc_check_vendor(&topo, 0x15b3, 0x0207),
       "p6-b200: pnet/nvd has an InfiniBand HCA to open on");
    ok(PMIX_SUCCESS == pmix_hwloc_check_vendor_baseclass(&topo, 0x10de, 0x03),
       "p6-b200: pgpu/nvd has NVIDIA GPUs to open on");

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    good = (PMIX_SUCCESS == rc && 8 == ndevs);
    for (n = 0; good && n < ndevs; n++) {
        good = (NULL != devs[n].busid && NULL != devs[n].dev.osname
                && 0 == strcmp(devs[n].dev.osname, devs[n].busid)
                && 0x10de == devs[n].pci_vendor && 0x0302 == devs[n].pci_class
                && NULL == devs[n].vendor_id && NULL == devs[n].selector);
    }
    ok(good, "p6-b200: eight GPUs with no OS device, each named by its bus id");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_NETWORK | PMIX_DEVTYPE_OPENFABRICS,
                                NULL, &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 18 == ndevs, "p6-b200: one device per network function");
    good = (PMIX_SUCCESS == rc);
    for (n = 0; good && n < ndevs; n++) {
        good = (NULL != devs[n].selector && NULL != devs[n].dev.osname
                && 0 == strcmp(devs[n].selector, devs[n].dev.osname));
        if (!good) {
            break;
        }
        if (0x1d0f == devs[n].pci_vendor && PMIX_DEVTYPE_NETWORK == devs[n].dev.type) {
            ++nena;
        } else if (0x1d0f == devs[n].pci_vendor && PMIX_DEVTYPE_OPENFABRICS == devs[n].dev.type) {
            good = zero_sysimage_uuid(devs[n].dev.uuid, nguid);
            ++nefa;
        } else if (0x15b3 == devs[n].pci_vendor && 0x0207 == devs[n].pci_class
                   && PMIX_DEVTYPE_OPENFABRICS == devs[n].dev.type && nib < 2) {
            good = (0 == strcmp(devs[n].dev.osname, ib[nib])
                    && 2 == sscanf(devs[n].dev.uuid, "fab://%19[0-9a-fA-F:]::%19[0-9a-fA-F:]",
                                   lnguid[nib], sguid[nib]));
            ++nib;
        } else {
            good = false;
        }
    }
    ok(good && 8 == nena && 8 == nefa && 2 == nib,
       "p6-b200: eight ENA interfaces, eight EFA devices and two InfiniBand ports");
    /* the two ports of one adapter share a SysImageGUID and keep their own
     * NodeGUIDs, so they are two devices under one system image */
    ok(good && 2 == nib && 0 == strcmp(sguid[0], sguid[1]) && 0 != strcmp(lnguid[0], lnguid[1]),
       "p6-b200: the InfiniBand ports are told apart by NodeGUID under one SysImageGUID");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* the HCA is named by what NCCL and UCX call it */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_OPENFABRICS, "0000:74:00.0",
                                &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && 0 == strcmp(devs[0].selector, "ibp116s0f0"),
       "p6-b200: an InfiniBand port found by bus id is named by its verbs device");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
    }
    free_topo(&topo);
}

/* A GPU hwloc could not name, named from the NVIDIA driver instead.
 *
 * pmix_hwloc_add_driver_identities() reads
 * <root>/driver/nvidia/gpus/<busid>/information and records the "GPU UUID"
 * line on the PCI function as NVIDIAUUID.  These tests build that tree under
 * a temporary directory, in the format the driver writes, for three
 * fixtures:
 *
 *   drm-4gpu    four H200s as a distro hwloc sees them - render and card
 *               nodes, no identity.  Three get a driver file; the fourth
 *               gets the all-'?' identity the driver prints for a GPU it has
 *               not initialized, and must stay unnamed.
 *   nvml-4gpu   the same machine with NVML, and so the same bus ids.  NVML's
 *               identity is the authority and must not be touched, however
 *               the driver files disagree.
 *   slingshot   four A100s that are bare PCI functions, no OS device at
 *               all.  An identity on the function names them too.
 */
static bool write_driver_file(const char *root, const char *busid, const char *uuid,
                              char ***made)
{
    char path[1024];
    const char *parts[] = {"driver", "nvidia", "gpus", busid, NULL};
    size_t n, len;
    FILE *fp;

    len = (size_t) snprintf(path, sizeof(path), "%s", root);
    for (n = 0; NULL != parts[n]; n++) {
        len += (size_t) snprintf(path + len, sizeof(path) - len, "/%s", parts[n]);
        if (0 == mkdir(path, 0700)) {
            /* only what this test created is its to remove */
            PMIx_Argv_append_nosize(made, path);
        } else if (EEXIST != errno) {
            return false;
        }
    }
    snprintf(path + len, sizeof(path) - len, "/information");
    fp = fopen(path, "w");
    if (NULL == fp) {
        return false;
    }
    /* the driver's own layout: a label, a colon, and tab/space padding */
    fprintf(fp, "Model: \t\t NVIDIA H200\n"
                "IRQ:   \t\t 112\n"
                "GPU UUID: \t %s\n"
                "Video BIOS: \t 96.00.af.00.01\n"
                "Bus Type: \t PCIe\n"
                "DMA Size: \t 52 bits\n"
                "DMA Mask: \t 0xfffffffffffff\n"
                "Bus Location: \t %s\n"
                "Device Minor: \t 0\n"
                "GPU Excluded:\t No\n", uuid, busid);
    fclose(fp);
    PMIx_Argv_append_nosize(made, path);
    return true;
}

static void remove_driver_tree(const char *root, char **made)
{
    int n;

    for (n = PMIx_Argv_count(made) - 1; 0 <= n; n--) {
        if (0 != unlink(made[n])) {
            (void) rmdir(made[n]);
        }
    }
    PMIx_Argv_free(made);
    (void) rmdir(root);
}

static void test_driver_identities(const char *dir)
{
    static const char *uuids[] = {
        "GPU-0a1b2c3d-0000-1111-2222-333344445555",
        "GPU-0a1b2c3d-0000-1111-2222-333344445556",
        "GPU-0a1b2c3d-0000-1111-2222-333344445557",
        /* split so no "??-" trigraph appears in the source */
        "GPU-????????" "-????" "-????" "-????" "-????????????",
    };
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    size_t ndevs = 0, n;
    char path[1024], root[1024], busids[4][32], *xml = NULL;
    char *nvml[4] = {NULL, NULL, NULL, NULL};
    char **made = NULL;
    const char *tmp;
    hwloc_topology_t t;
    pmix_status_t rc;
    unsigned added;
    bool good;
    int len;

    tmp = getenv("TMPDIR");
    snprintf(root, sizeof(root), "%s/pmix-nvproc-XXXXXX", (NULL == tmp) ? "/tmp" : tmp);
    if (NULL == mkdtemp(root)) {
        ok(false, "driver: a scratch procfs root can be made");
        return;
    }

    ok(0 == pmix_hwloc_add_driver_identities(NULL, root), "driver: no topology, nothing added");

    snprintf(path, sizeof(path), "%s/drm-4gpu.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "driver: drm-4gpu.xml loads");
        remove_driver_tree(root, made);
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    good = (PMIX_SUCCESS == rc && 4 == ndevs);
    ok(good, "driver: drm-4gpu has four GPUs");
    for (n = 0; good && n < 4; n++) {
        snprintf(busids[n], sizeof(busids[n]), "%s", devs[n].busid);
        good = (NULL == devs[n].vendor_id);
    }
    ok(good, "driver: and none of them can be named before the driver is asked");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }
    if (4 != ndevs) {
        free_topo(&topo);
        remove_driver_tree(root, made);
        return;
    }

    /* an empty root - no driver loaded - names nothing */
    ok(0 == pmix_hwloc_add_driver_identities((hwloc_topology_t) topo.topology, root),
       "driver: no driver files, nothing added");

    for (n = 0; n < 4; n++) {
        if (!write_driver_file(root, busids[n], uuids[n], &made)) {
            ok(false, "driver: the fake driver tree can be written");
        }
    }

    added = pmix_hwloc_add_driver_identities((hwloc_topology_t) topo.topology, root);
    ok(3 == added, "driver: three initialized GPUs are named, the uninitialized one is not");
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
    good = (PMIX_SUCCESS == rc && 4 == ndevs);
    for (n = 0; good && n < 3; n++) {
        good = (NULL != devs[n].vendor_id && 0 == strcmp(devs[n].vendor_id, uuids[n])
                && NULL != devs[n].vendor && 0 == strcmp(devs[n].vendor, "NVIDIA")
                && NULL != devs[n].selector && 0 == strcmp(devs[n].selector, uuids[n]));
    }
    ok(good, "driver: each named GPU carries the driver's identity as NVML would give it");
    ok(good && NULL == devs[3].vendor_id && NULL == devs[3].vendor
           && NULL == devs[3].selector,
       "driver: a '?' identity leaves the GPU unnamed");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* the identity is a name a caller may use */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, uuids[1], &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs && NULL != devs[0].busid
           && 0 == strcmp(devs[0].busid, busids[1]),
       "driver: a GPU is found by the identity the driver gave it");
    if (NULL != devs) {
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }

    /* asking again records nothing twice */
    ok(0 == pmix_hwloc_add_driver_identities((hwloc_topology_t) topo.topology, root),
       "driver: a second pass adds nothing");

    /* it travels: the HNP reads this topology as the XML the daemon sent */
    good = (0 == hwloc_topology_export_xmlbuffer((hwloc_topology_t) topo.topology,
                                                 &xml, &len, 0));
    ok(good, "driver: the annotated topology exports");
    if (good) {
        good = (0 == hwloc_topology_init(&t));
        if (good && (0 != hwloc_topology_set_xmlbuffer(t, xml, len)
                     || 0 != hwloc_topology_set_io_types_filter(t, HWLOC_TYPE_FILTER_KEEP_IMPORTANT)
                     || 0 != hwloc_topology_load(t))) {
            hwloc_topology_destroy(t);
            good = false;
        }
        hwloc_free_xmlbuffer((hwloc_topology_t) topo.topology, xml);
    }
    free_topo(&topo);
    if (good) {
        topo.topology = t;
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
        good = (PMIX_SUCCESS == rc && 4 == ndevs);
        for (n = 0; good && n < 3; n++) {
            good = (NULL != devs[n].vendor_id && 0 == strcmp(devs[n].vendor_id, uuids[n]));
        }
        if (NULL != devs) {
            pmix_hwloc_release_devices(devs, ndevs);
            devs = NULL;
        }
        free_topo(&topo);
    }
    ok(good, "driver: the identities survive the round trip through XML");

    /* the same bus ids with NVML present: NVML's identity stands */
    snprintf(path, sizeof(path), "%s/nvml-4gpu.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "driver: nvml-4gpu.xml loads");
    } else {
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
        good = (PMIX_SUCCESS == rc && 4 == ndevs);
        for (n = 0; good && n < 4; n++) {
            good = (NULL != devs[n].vendor_id && 0 == strcmp(devs[n].busid, busids[n]));
            if (good) {
                nvml[n] = strdup(devs[n].vendor_id);
            }
        }
        ok(good, "driver: nvml-4gpu is the same machine, already named");
        if (NULL != devs) {
            pmix_hwloc_release_devices(devs, ndevs);
            devs = NULL;
        }
        ok(0 == pmix_hwloc_add_driver_identities((hwloc_topology_t) topo.topology, root),
           "driver: a GPU NVML named is left alone");
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, NULL, &devs, &ndevs);
        good = (PMIX_SUCCESS == rc && 4 == ndevs);
        for (n = 0; good && n < 4; n++) {
            good = (NULL != nvml[n] && NULL != devs[n].vendor_id
                    && 0 == strcmp(devs[n].vendor_id, nvml[n]));
        }
        ok(good, "driver: and still carries NVML's identity");
        if (NULL != devs) {
            pmix_hwloc_release_devices(devs, ndevs);
            devs = NULL;
        }
        free_topo(&topo);
    }
    for (n = 0; n < 4; n++) {
        free(nvml[n]);
    }

    /* a GPU with no OS device at all is named from its function */
    snprintf(path, sizeof(path), "%s/slingshot.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "driver: slingshot.xml loads");
    } else {
        (void) write_driver_file(root, "0000:41:00.0", uuids[0], &made);
        ok(1 == pmix_hwloc_add_driver_identities((hwloc_topology_t) topo.topology, root),
           "driver: a bare 3D controller is named");
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_GPU, "0000:41:00.0",
                                    &devs, &ndevs);
        ok(PMIX_SUCCESS == rc && 1 == ndevs && NULL != devs[0].vendor_id
               && 0 == strcmp(devs[0].vendor_id, uuids[0]) && NULL != devs[0].selector
               && 0 == strcmp(devs[0].selector, uuids[0])
               && NULL != devs[0].dev.osname && 0 == strcmp(devs[0].dev.osname, "0000:41:00.0"),
           "driver: and is still named by its bus id, now with an identity and a selector");
        if (NULL != devs) {
            pmix_hwloc_release_devices(devs, ndevs);
            devs = NULL;
        }
        free_topo(&topo);
    }

    remove_driver_tree(root, made);
}

/* A network interface answers to its hardware address - the MAC of an
 * Ethernet port, the 20-byte address of an IP-over-InfiniBand one - which
 * is what the ipv4:// and ipv6:// uuids carry after the scheme.  An
 * address two interfaces share names both, and so cannot be an origin. */
static void test_mac_names(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    pmix_device_distance_t *dist = NULL;
    size_t ndevs = 0, ndist = 0, i;
    const char *macs[] = {"00:0a:f7:11:00:00", "00:0A:F7:11:00:00"};
    char path[PMIX_PATH_MAX];
    pmix_status_t rc;

    /* an Ethernet MAC, in either case, names its port's function */
    snprintf(path, sizeof(path), "%s/rdma-fabrics.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "mac: rdma-fabrics.xml loads");
        return;
    }
    for (i = 0; i < sizeof(macs) / sizeof(macs[0]); i++) {
        rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, macs[i],
                                    &devs, &ndevs);
        if (PMIX_SUCCESS != rc || 1 != ndevs) {
            fprintf(stderr, "  mac \"%s\": rc %d, %u devices\n", macs[i], rc,
                    (unsigned) ndevs);
        }
        ok(PMIX_SUCCESS == rc && 1 == ndevs && NULL != devs[0].busid
               && 0 == strcmp(devs[0].busid, "0000:11:00.0"),
           "mac: an Ethernet MAC names its port");
        pmix_hwloc_release_devices(devs, ndevs);
        devs = NULL;
    }
    /* one digit off is nobody's */
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, "00:0a:f7:11:00:01",
                                &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 0 == ndevs, "mac: an address no interface has names nothing");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    free_topo(&topo);

    /* a 20-byte IP-over-InfiniBand address names the adapter */
    if (0 != load_multi_rc(dir, &topo)) {
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN,
                                "00:00:10:87:fe:80:00:00:00:00:00:00:b8:59:9f:03:00:a1:b2:c3",
                                &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 1 == ndevs, "mac: an IPoIB hardware address names its adapter");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    free_topo(&topo);

    /* Azure's accelerated networking gives the synthetic interface and its
     * VF one MAC: the address names both, which is the honest answer for
     * PMIX_DEVICE_ID and an ambiguity for an origin */
    snprintf(path, sizeof(path), "%s/test-topo.xml", dir);
    if (0 != load_topo_file(path, &topo)) {
        ok(false, "mac: test-topo.xml loads");
        return;
    }
    rc = pmix_hwloc_get_devices(&topo, TESTHOST, PMIX_DEVTYPE_UNKNOWN, "60:45:bd:45:45:87",
                                &devs, &ndevs);
    ok(PMIX_SUCCESS == rc && 2 == ndevs, "mac: a shared MAC names every interface carrying it");
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    rc = dist_from(&topo, "60:45:bd:45:45:87", &dist, &ndist);
    ok(PMIX_ERR_BAD_PARAM == rc && NULL == dist,
       "mac: a shared MAC is refused as an origin rather than guessed at");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
    }
    free_topo(&topo);
}

/* Load one PMIX_DEVICE_ID/PMIX_DEVICE_DIST_ORIGIN value as an array of
 * devices named as given (NULL leaves that name unset) */
static void load_devarray(pmix_info_t *info, const char *key, size_t n,
                          const char **osnames, const char **uuids)
{
    pmix_data_array_t *da;
    pmix_device_t *d;
    size_t i;

    /* Built in place rather than with PMIx_Data_array_create(), which
     * returns NULL for n == 0: the empty case must be an array of no
     * devices, not a missing one. The info takes ownership. */
    da = (pmix_data_array_t *) calloc(1, sizeof(pmix_data_array_t));
    if (NULL == da) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    PMIx_Data_array_construct(da, n, PMIX_DEVICE);
    d = (pmix_device_t *) da->array;
    for (i = 0; i < n; i++) {
        d[i].osname = (NULL == osnames || NULL == osnames[i]) ? NULL : strdup(osnames[i]);
        d[i].uuid = (NULL == uuids || NULL == uuids[i]) ? NULL : strdup(uuids[i]);
        d[i].type = PMIX_DEVTYPE_OPENFABRICS;
    }
    PMIX_LOAD_KEY(info->key, key);
    info->value.type = PMIX_DATA_ARRAY;
    info->value.data.darray = da;
}

/* is "name" among the osnames of the result? */
static bool dist_has(const pmix_device_distance_t *dist, size_t ndist, const char *name)
{
    size_t i;

    for (i = 0; i < ndist; i++) {
        if (NULL != dist[i].osname && 0 == strcmp(dist[i].osname, name)) {
            return true;
        }
    }
    return false;
}

/* PMIX_DEVICE_ID and PMIX_DEVICE_DIST_ORIGIN accept a pmix_device_t, or the
 * array of them PMIx_Get returns for a process's own assignment, so a
 * process can hand its assignment straight back. */
static void test_device_struct_inputs(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_hwloc_device_t *devs = NULL;
    pmix_device_distance_t *dist = NULL, *ref = NULL;
    pmix_device_t dev;
    pmix_value_t val;
    pmix_info_t info[3], *out = NULL;
    pmix_device_type_t oftype = PMIX_DEVTYPE_OPENFABRICS;
    size_t ndevs = 0, ndist = 0, nref = 0, nout = 0, i;
    char **names = NULL;
    const char *two[] = {"mlx5_0", "rdmap32s0"};
    const char *gpu[] = {"cuda0"};
    const char *both[] = {"cuda0", "cuda1"};
    char *localuuid = NULL;
    bool good;
    pmix_status_t rc;

    /* --- what a value names --- */
    PMIX_VALUE_CONSTRUCT(&val);
    rc = pmix_hwloc_device_names(&val, &names);
    ok(PMIX_ERR_BAD_PARAM == rc, "device names: an undefined value names nothing");
    PMIx_Value_load(&val, "mlx5_0", PMIX_STRING);
    rc = pmix_hwloc_device_names(&val, &names);
    ok(PMIX_SUCCESS == rc && 1 == PMIx_Argv_count(names) && 0 == strcmp(names[0], "mlx5_0"),
       "device names: a string is the name");
    PMIx_Argv_free(names);
    names = NULL;
    PMIX_VALUE_DESTRUCT(&val);

    /* a device is resolved by its osname when it has one: a uuid carries
     * the producer's node name, which is not this node's here */
    PMIx_Device_construct(&dev);
    dev.osname = (char *) "mlx5_0";
    dev.uuid = (char *) "fab://some-other-name::mlx5_0";
    PMIX_VALUE_CONSTRUCT(&val);
    PMIx_Value_load(&val, &dev, PMIX_DEVICE);
    rc = pmix_hwloc_device_names(&val, &names);
    ok(PMIX_SUCCESS == rc && 1 == PMIx_Argv_count(names) && 0 == strcmp(names[0], "mlx5_0"),
       "device names: a device is named by its osname first");
    PMIx_Argv_free(names);
    names = NULL;
    PMIX_VALUE_DESTRUCT(&val);
    dev.osname = NULL;
    PMIX_VALUE_CONSTRUCT(&val);
    PMIx_Value_load(&val, &dev, PMIX_DEVICE);
    rc = pmix_hwloc_device_names(&val, &names);
    ok(PMIX_SUCCESS == rc && 1 == PMIx_Argv_count(names)
           && 0 == strcmp(names[0], "fab://some-other-name::mlx5_0"),
       "device names: and by its uuid when it has no osname");
    PMIx_Argv_free(names);
    names = NULL;
    PMIX_VALUE_DESTRUCT(&val);
    dev.uuid = NULL;
    PMIX_VALUE_CONSTRUCT(&val);
    PMIx_Value_load(&val, &dev, PMIX_DEVICE);
    rc = pmix_hwloc_device_names(&val, &names);
    ok(PMIX_ERR_BAD_PARAM == rc, "device names: a device with neither name is refused");
    PMIx_Argv_free(names);
    names = NULL;
    PMIX_VALUE_DESTRUCT(&val);

    /* an empty array must not read as "no device named" - that would
     * widen the request to every device on the node */
    PMIX_INFO_CONSTRUCT(&info[0]);
    load_devarray(&info[0], PMIX_DEVICE_ID, 0, NULL, NULL);
    rc = pmix_hwloc_device_names(&info[0].value, &names);
    ok(PMIX_ERR_BAD_PARAM == rc, "device names: an empty array is refused");
    PMIx_Argv_free(names);
    names = NULL;
    PMIX_INFO_DESTRUCT(&info[0]);

    /* ...and neither may a value that names a data array and carries none */
    PMIX_VALUE_CONSTRUCT(&val);
    val.type = PMIX_DATA_ARRAY;
    val.data.darray = NULL;
    rc = pmix_hwloc_device_names(&val, &names);
    ok(PMIX_ERR_BAD_PARAM == rc && NULL == names, "device names: a missing array is refused");
    PMIx_Argv_free(names);
    names = NULL;

    if (0 != load_multi_rc(dir, &topo)) {
        return;
    }

    /* --- an origin given as a device measures what its name measures --- */
    rc = dist_from(&topo, "cuda0", &ref, &nref);
    ok(PMIX_SUCCESS == rc && 0 < nref, "device input: reference distances from cuda0");
    PMIX_INFO_CONSTRUCT(&info[0]);
    PMIX_INFO_CONSTRUCT(&info[1]);
    load_devarray(&info[0], PMIX_DEVICE_DIST_ORIGIN, 1, gpu, NULL);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_TYPE, &oftype, PMIX_DEVTYPE);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    good = (PMIX_SUCCESS == rc && ndist == nref);
    for (i = 0; good && i < ndist; i++) {
        good = (0 == strcmp(dist[i].osname, ref[i].osname) && dist[i].mindist == ref[i].mindist);
    }
    ok(good, "device input: an assignment of one device is accepted as the origin");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
        dist = NULL;
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    /* ...but an origin must be one place */
    PMIX_INFO_CONSTRUCT(&info[0]);
    load_devarray(&info[0], PMIX_DEVICE_DIST_ORIGIN, 2, both, NULL);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    ok(PMIX_ERR_BAD_PARAM == rc && NULL == dist && 0 == ndist,
       "device input: an origin naming two devices is refused");
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    /* --- PMIX_DEVICE_ID given as an assignment selects exactly those --- */
    PMIX_INFO_CONSTRUCT(&info[0]);
    PMIX_INFO_CONSTRUCT(&info[1]);
    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_DIST_ORIGIN, "cuda0", PMIX_STRING);
    load_devarray(&info[1], PMIX_DEVICE_ID, 2, two, NULL);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    ok(PMIX_SUCCESS == rc && 2 == ndist && dist_has(dist, ndist, "mlx5_0")
           && dist_has(dist, ndist, "rdmap32s0"),
       "device input: an assignment of two devices selects both, and nothing else");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
        dist = NULL;
    }
    PMIX_INFO_DESTRUCT(&info[1]);

    /* a device carrying only a uuid is found by it - one built for this
     * node, as compute_distances measures against pmix_globals.hostname */
    rc = pmix_hwloc_get_devices(&topo, pmix_globals.hostname, PMIX_DEVTYPE_OPENFABRICS,
                                "mlx5_0", &devs, &ndevs);
    if (PMIX_SUCCESS == rc && 1 == ndevs && NULL != devs[0].dev.uuid) {
        localuuid = strdup(devs[0].dev.uuid);
    }
    pmix_hwloc_release_devices(devs, ndevs);
    devs = NULL;
    ok(NULL != localuuid, "device input: mlx5_0 has a uuid on this node");
    if (NULL != localuuid) {
        const char *u[] = {localuuid};
        PMIX_INFO_CONSTRUCT(&info[1]);
        load_devarray(&info[1], PMIX_DEVICE_ID, 1, NULL, u);
        rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
        ok(PMIX_SUCCESS == rc && 1 == ndist && dist_has(dist, ndist, "mlx5_0"),
           "device input: a device with only a uuid is found by it");
        if (NULL != dist) {
            PMIx_Device_distance_free(dist, ndist);
            dist = NULL;
        }
        PMIX_INFO_DESTRUCT(&info[1]);
        free(localuuid);
    }

    /* a value of any other shape is still refused */
    PMIX_INFO_CONSTRUCT(&info[1]);
    i = 7;
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_ID, &i, PMIX_SIZE);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    ok(PMIX_ERR_BAD_PARAM == rc && NULL == dist,
       "device input: a PMIX_DEVICE_ID that is neither a name nor a device is refused");
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[0]);

    /* --- what is relayed to a server: strings only, in the caller's order --- */
    PMIX_INFO_CONSTRUCT(&info[0]);
    PMIX_INFO_CONSTRUCT(&info[1]);
    PMIX_INFO_CONSTRUCT(&info[2]);
    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_TYPE, &oftype, PMIX_DEVTYPE);
    load_devarray(&info[1], PMIX_DEVICE_ID, 2, two, NULL);
    load_devarray(&info[2], PMIX_DEVICE_DIST_ORIGIN, 1, gpu, NULL);
    rc = pmix_hwloc_device_ids_to_strings(info, 3, &out, &nout);
    ok(PMIX_SUCCESS == rc && 4 == nout && NULL != out
           && PMIX_CHECK_KEY(&out[0], PMIX_DEVICE_TYPE) && PMIX_DEVTYPE == out[0].value.type
           && PMIX_CHECK_KEY(&out[1], PMIX_DEVICE_ID) && PMIX_STRING == out[1].value.type
           && 0 == strcmp(out[1].value.data.string, "mlx5_0")
           && PMIX_CHECK_KEY(&out[2], PMIX_DEVICE_ID) && PMIX_STRING == out[2].value.type
           && 0 == strcmp(out[2].value.data.string, "rdmap32s0")
           && PMIX_CHECK_KEY(&out[3], PMIX_DEVICE_DIST_ORIGIN) && PMIX_STRING == out[3].value.type
           && 0 == strcmp(out[3].value.data.string, "cuda0"),
       "relay: devices become one string per device, in order");
    if (NULL != out) {
        PMIx_Info_free(out, nout);
        out = NULL;
    }
    /* the converted directives answer as the originals do */
    rc = pmix_hwloc_device_ids_to_strings(info, 3, &out, &nout);
    if (PMIX_SUCCESS == rc && NULL != out) {
        rc = pmix_hwloc_compute_distances(&topo, NULL, out, nout, &dist, &ndist);
        ok(PMIX_SUCCESS == rc && 2 == ndist && dist_has(dist, ndist, "mlx5_0")
               && dist_has(dist, ndist, "rdmap32s0"),
           "relay: the converted request selects the same devices");
        if (NULL != dist) {
            PMIx_Device_distance_free(dist, ndist);
            dist = NULL;
        }
        PMIx_Info_free(out, nout);
        out = NULL;
    }
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[2]);
    /* nothing to convert: relay the caller's array as it stands */
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_ID, "mlx5_0", PMIX_STRING);
    rc = pmix_hwloc_device_ids_to_strings(info, 2, &out, &nout);
    ok(PMIX_SUCCESS == rc && NULL == out && 0 == nout,
       "relay: an all-string request is left alone");
    PMIX_INFO_DESTRUCT(&info[1]);
    /* an origin of two devices cannot be relayed either */
    load_devarray(&info[1], PMIX_DEVICE_DIST_ORIGIN, 2, both, NULL);
    rc = pmix_hwloc_device_ids_to_strings(info, 2, &out, &nout);
    ok(PMIX_ERR_BAD_PARAM == rc && NULL == out, "relay: a two-device origin is refused");
    PMIX_INFO_DESTRUCT(&info[1]);
    PMIX_INFO_DESTRUCT(&info[0]);

    PMIx_Device_distance_free(ref, nref);
    free_topo(&topo);
}

/* PMIX_DEVICE_TYPE was read out of the value union without a look at the
 * type tag, so a string handed in as the type became a bitmask made of
 * its pointer's bits */
static void test_device_type_tag(const char *dir)
{
    pmix_topology_t topo = PMIX_TOPOLOGY_STATIC_INIT;
    pmix_device_distance_t *dist = NULL, *ref = NULL;
    pmix_info_t info[2];
    uint64_t u64 = PMIX_DEVTYPE_OPENFABRICS;
    size_t ndist = 0, nref = 0, i;
    bool good;
    pmix_status_t rc;

    if (0 != load_multi_rc(dir, &topo)) {
        return;
    }
    rc = dist_from(&topo, "cuda0", &ref, &nref);
    ok(PMIX_SUCCESS == rc && 0 < nref, "device type: reference distances from cuda0");

    PMIX_INFO_CONSTRUCT(&info[0]);
    PMIX_INFO_CONSTRUCT(&info[1]);
    PMIX_INFO_LOAD(&info[0], PMIX_DEVICE_DIST_ORIGIN, "cuda0", PMIX_STRING);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_TYPE, "openfabrics", PMIX_STRING);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    ok(PMIX_ERR_BAD_PARAM == rc && NULL == dist && 0 == ndist,
       "device type: a PMIX_DEVICE_TYPE that is not a device type is refused");
    PMIX_INFO_DESTRUCT(&info[1]);

    /* a uint64_t is the same bits, and was honored before */
    PMIX_INFO_CONSTRUCT(&info[1]);
    PMIX_INFO_LOAD(&info[1], PMIX_DEVICE_TYPE, &u64, PMIX_UINT64);
    rc = pmix_hwloc_compute_distances(&topo, NULL, info, 2, &dist, &ndist);
    good = (PMIX_SUCCESS == rc && ndist == nref);
    for (i = 0; good && i < ndist; i++) {
        good = (0 == strcmp(dist[i].osname, ref[i].osname));
    }
    ok(good, "device type: one loaded as a PMIX_UINT64 still selects");
    if (NULL != dist) {
        PMIx_Device_distance_free(dist, ndist);
    }
    PMIX_INFO_DESTRUCT(&info[0]);
    PMIX_INFO_DESTRUCT(&info[1]);

    PMIx_Device_distance_free(ref, nref);
    free_topo(&topo);
}

int main(int argc, char **argv)
{
    const char *dir;

    (void) argc;
    (void) argv;

#ifndef PMIX_TEST_TOPO_DIR
    fprintf(stderr, "SKIP: no topology directory configured\n");
    return 77;
#else
    dir = PMIX_TEST_TOPO_DIR;
#endif

    /* compute_distances() reads this for the local node it measures; the
     * enumerator no longer reads it at all */
    if (NULL == pmix_globals.hostname) {
        pmix_globals.hostname = strdup("testhost");
    }

    test_topo2(dir);
    test_topo1(dir);
    test_distances_agree(dir);
    test_uuid_names_the_node(dir);
    test_vendor_identity(dir);
    test_device_selector(dir);
    test_amd_selector(dir);
    test_vendor_check(dir);
    test_unnamed_osdev(dir);
    test_fabric_uuids(dir);
    test_named_devices(dir);
    test_device_distances(dir);
    test_slingshot_names(dir);
    test_3d_controllers(dir);
    test_aws_p5en(dir);
    test_aws_p6_b200(dir);
    test_driver_identities(dir);
    test_mac_names(dir);
    test_device_struct_inputs(dir);
    test_device_type_tag(dir);

    fprintf(stderr, "%s: %d checks, %d failures\n",
            (0 == failures) ? "PASS" : "FAIL", checks, failures);
    return (0 == failures) ? 0 : 1;
}
