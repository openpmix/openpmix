/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 */

/*
 * What a client will adopt as a shared-memory topology.
 *
 * A server can name a file holding its topology in shared memory
 * (PMIX_HWLOC_SHMEM_FILE, with the address and size to map it at), and a
 * client adopts it during PMIx_Init rather than discovering its own. The
 * client opens it without blocking and without following a symlink at
 * the name, and adopts it only if it is a regular file belonging to the
 * client's user or to root, that nobody but its owner can write, that has
 * no second link, and that holds at least the size it was given.
 * Anything else is passed over and the client discovers the topology
 * itself.
 *
 * The server here registers a job whose data names such a file, forks a
 * client into it, and requires the client's PMIx_Init to complete. A
 * client stuck opening a FIFO is killed after a timeout and fails.
 *
 * The write-bit and link checks pass over a file that hwloc would
 * otherwise map, so those cases name a real segment, written here with
 * hwloc_shmem_topology_write(), and the client reports whether the
 * topology it was handed lives inside that mapping. A segment with only
 * its owner's bits is adopted - which is what shows the other cases can
 * tell adoption from discovery. The segment has to be mapped at the same
 * address in both processes, which takes pmix_vmem_find_hole(), and that
 * scans /proc/self/maps: where there is none those cases are skipped.
 */

#include "src/include/pmix_config.h"
#include "include/pmix.h"
#include "include/pmix_server.h"
#include "src/include/pmix_globals.h"
#include "src/util/pmix_argv.h"
#include "src/util/pmix_vmem.h"

#include <hwloc.h>
#include <hwloc/shmem.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define ADOPT_NSPACE "hwloc-adopt"

/* a client's exit status when the topology it holds is the segment's */
#define ADOPT_ADOPTED 3

extern char **environ;

static pmix_server_module_t mymodule = {0};

static int npass = 0;
static int nfail = 0;

static void report(const char *name, int passed, const char *detail)
{
    if (passed) {
        fprintf(stdout, "  PASS: %s\n", name);
        ++npass;
    } else {
        fprintf(stdout, "  FAIL: %s (%s)\n", name, detail);
        ++nfail;
    }
}

static volatile bool regdone = false;

static void regcbfunc(pmix_status_t status, void *cbdata)
{
    (void) status;
    (void) cbdata;
    regdone = true;
}

/* a job of one process whose data names "file", at "addr" and "size",
 * as the topology segment */
static pmix_status_t register_job(const char *nspace, const char *file, size_t addr,
                                  size_t size)
{
    pmix_info_t info[6];
    pmix_nspace_t ns;
    pmix_proc_t p0;
    pmix_status_t rc;
    char *noderegex = NULL, *ppnregex = NULL;
    uint32_t jsize = 1;
    int n;

    PMIx_generate_regex(pmix_globals.hostname, &noderegex);
    PMIx_generate_ppn("0", &ppnregex);

    PMIX_INFO_LOAD(&info[0], PMIX_NODE_MAP, noderegex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[1], PMIX_PROC_MAP, ppnregex, PMIX_REGEX);
    PMIX_INFO_LOAD(&info[2], PMIX_HWLOC_SHMEM_FILE, file, PMIX_STRING);
    PMIX_INFO_LOAD(&info[3], PMIX_HWLOC_SHMEM_ADDR, &addr, PMIX_SIZE);
    PMIX_INFO_LOAD(&info[4], PMIX_HWLOC_SHMEM_SIZE, &size, PMIX_SIZE);
    PMIX_INFO_LOAD(&info[5], PMIX_JOB_SIZE, &jsize, PMIX_UINT32);

    PMIX_LOAD_NSPACE(ns, nspace);
    rc = PMIx_server_register_nspace(ns, 1, info, 6, NULL, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        rc = PMIX_SUCCESS;
    }
    for (n = 0; n < 6; n++) {
        PMIX_INFO_DESTRUCT(&info[n]);
    }
    free(noderegex);
    free(ppnregex);
    if (PMIX_SUCCESS != rc) {
        return rc;
    }

    regdone = false;
    PMIX_LOAD_PROCID(&p0, nspace, 0);
    rc = PMIx_server_register_client(&p0, geteuid(), getegid(), NULL, regcbfunc, NULL);
    if (PMIX_OPERATION_SUCCEEDED == rc) {
        return PMIX_SUCCESS;
    }
    if (PMIX_SUCCESS != rc) {
        return rc;
    }
    for (n = 0; n < 400 && !regdone; n++) {
        usleep(50000);
    }
    return PMIX_SUCCESS;
}

/* With a range, say whether the topology this client holds is the one in
 * [addr, addr + size): an adopted topology's objects are the segment's
 * own, where one the client discovered or read from XML is in its heap */
static int run_client(const char *addrstr, const char *sizestr)
{
    pmix_proc_t me;
    pmix_topology_t topo = {0};
    hwloc_obj_t root;
    uintptr_t addr, size, where;
    int ret = 0;

    if (PMIX_SUCCESS != PMIx_Init(&me, NULL, 0)) {
        return 1;
    }
    if (NULL != addrstr && NULL != sizestr) {
        if (PMIX_SUCCESS != PMIx_Load_topology(&topo) || NULL == topo.topology) {
            ret = 2;
        } else {
            addr = (uintptr_t) strtoull(addrstr, NULL, 0);
            size = (uintptr_t) strtoull(sizestr, NULL, 0);
            root = hwloc_get_root_obj((hwloc_topology_t) topo.topology);
            where = (uintptr_t) root;
            if (addr <= where && where - addr < size) {
                ret = ADOPT_ADOPTED;
            }
        }
    }
    if (PMIX_SUCCESS != PMIx_Finalize(NULL, 0) && 0 == ret) {
        ret = 1;
    }
    return ret;
}

/* start the client of "nspace" and say how it ended: its exit status,
 * -1 if it could not be started, -2 if it never finished. A non-NULL
 * "addrstr" and "sizestr" ask it to report whether it adopted that range */
static int connect_client(const char *self, const char *nspace, const char *addrstr,
                          const char *sizestr)
{
    char **client_env = NULL;
    char *client_argv[5];
    pmix_proc_t p0;
    pid_t child, r;
    int status = 0, i;

    PMIX_LOAD_PROCID(&p0, nspace, 0);
    client_env = PMIx_Argv_copy(environ);
    if (PMIX_SUCCESS != PMIx_server_setup_fork(&p0, &client_env)) {
        PMIx_Argv_free(client_env);
        return -1;
    }
    child = fork();
    if (0 > child) {
        PMIx_Argv_free(client_env);
        return -1;
    }
    if (0 == child) {
        client_argv[0] = (char *) self;
        client_argv[1] = (char *) "client";
        client_argv[2] = (char *) addrstr;
        client_argv[3] = (NULL == addrstr) ? NULL : (char *) sizestr;
        client_argv[4] = NULL;
        execve(self, client_argv, client_env);
        _exit(127);
    }
    PMIx_Argv_free(client_env);
    for (i = 0; i < 300; i++) {
        r = waitpid(child, &status, WNOHANG);
        if (child == r) {
            break;
        }
        usleep(100000);
    }
    if (300 == i) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        return -2;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void check(const char *self, const char *name, const char *nspace, const char *file)
{
    pmix_proc_t p0;
    int got;

    if (PMIX_SUCCESS != register_job(nspace, file, 0x10000000, 1 << 20)) {
        report(name, 0, "could not register the job");
        return;
    }
    got = connect_client(self, nspace, NULL, NULL);
    if (-2 == got) {
        report(name, 0, "the client's PMIx_Init never finished");
    } else {
        report(name, 0 == got, "the client did not initialize");
    }
    PMIX_LOAD_PROCID(&p0, nspace, 0);
    PMIx_server_deregister_client(&p0, NULL, NULL);
}

/* name the real segment "file" at [addr, addr + size) to a client, and
 * require it to have adopted it or not, as "want" says */
static void check_segment(const char *self, const char *name, const char *nspace,
                          const char *file, size_t addr, size_t size, bool want)
{
    char addrstr[32], sizestr[32];
    pmix_proc_t p0;
    int got;

    if (PMIX_SUCCESS != register_job(nspace, file, addr, size)) {
        report(name, 0, "could not register the job");
        return;
    }
    snprintf(addrstr, sizeof(addrstr), "0x%" PRIxPTR, (uintptr_t) addr);
    snprintf(sizestr, sizeof(sizestr), "0x%" PRIxPTR, (uintptr_t) size);
    got = connect_client(self, nspace, addrstr, sizestr);
    if (-2 == got) {
        report(name, 0, "the client's PMIx_Init never finished");
    } else if (ADOPT_ADOPTED == got) {
        report(name, want, "the client adopted the segment");
    } else if (0 == got) {
        report(name, !want, "the client did not adopt the segment");
    } else {
        report(name, 0, "the client did not initialize or load its topology");
    }
    PMIX_LOAD_PROCID(&p0, nspace, 0);
    PMIx_server_deregister_client(&p0, NULL, NULL);
}

/* write this machine's topology to "file" as an hwloc segment at an
 * address a freshly started client should find free too. Answers false,
 * with the reason in "why", when no segment could be made here */
static bool write_segment(const char *file, size_t *addrp, size_t *sizep, const char **why)
{
    hwloc_topology_t topo;
    size_t addr, size;
    int fd;
    bool ok = false;

    if (0 != hwloc_topology_init(&topo)) {
        *why = "hwloc_topology_init failed";
        return false;
    }
    if (0 != hwloc_topology_load(topo)) {
        *why = "hwloc_topology_load failed";
        goto done;
    }
    if (0 != hwloc_shmem_topology_get_length(topo, &size, 0)) {
        *why = "hwloc reports no shared-memory length";
        goto done;
    }
    if (PMIX_SUCCESS != pmix_vmem_find_hole(VMEM_HOLE_BIGGEST, &addr, size)) {
        *why = "no address-space hole can be found on this platform";
        goto done;
    }
    fd = open(file, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (0 > fd) {
        *why = "could not create the segment file";
        goto done;
    }
    if (0 != hwloc_shmem_topology_write(topo, fd, 0, (void *) addr, size, 0)) {
        *why = "hwloc_shmem_topology_write failed";
        close(fd);
        unlink(file);
        goto done;
    }
    close(fd);
    *addrp = addr;
    *sizep = size;
    ok = true;

done:
    hwloc_topology_destroy(topo);
    return ok;
}

int main(int argc, char **argv)
{
    char tmpl[] = "/tmp/pmix-hwloc-adopt-XXXXXX";
    char fifo[1100], slink[1100], shortfile[1100], segment[1100], seglink[1100], *dir;
    const char *why = NULL;
    size_t segaddr = 0, segsize = 0;
    bool have_segment;
    FILE *fp;

    setvbuf(stdout, NULL, _IONBF, 0);

    /* re-executed as our own client */
    if (1 < argc && 0 == strcmp(argv[1], "client")) {
        return run_client((3 < argc) ? argv[2] : NULL, (3 < argc) ? argv[3] : NULL);
    }

    fprintf(stdout, "\n=== client adoption of a shared-memory topology ===\n\n");
    dir = mkdtemp(tmpl);
    if (NULL == dir) {
        fprintf(stdout, "  FAIL: could not make a scratch directory\n");
        return 1;
    }
    snprintf(fifo, sizeof(fifo), "%s/fifo", dir);
    snprintf(slink, sizeof(slink), "%s/link", dir);
    snprintf(shortfile, sizeof(shortfile), "%s/short", dir);
    snprintf(segment, sizeof(segment), "%s/segment", dir);
    snprintf(seglink, sizeof(seglink), "%s/seglink", dir);
    if (0 != mkfifo(fifo, 0600) || 0 != symlink(fifo, slink)) {
        fprintf(stdout, "  FAIL: could not make the scratch files\n");
        return 1;
    }
    fp = fopen(shortfile, "w");
    if (NULL != fp) {
        fprintf(fp, "not a topology\n");
        fclose(fp);
    }

    /* before the server comes up, so that the hole is looked for in an
     * address space as close as this one gets to a starting client's */
    have_segment = write_segment(segment, &segaddr, &segsize, &why);

    if (PMIX_SUCCESS != PMIx_server_init(&mymodule, NULL, 0)) {
        fprintf(stdout, "  FAIL: PMIx_server_init\n");
        return 1;
    }

    check(argv[0], "a FIFO named as the segment is passed over", ADOPT_NSPACE "-fifo", fifo);
    check(argv[0], "a symlink named as the segment is passed over", ADOPT_NSPACE "-link", slink);
    check(argv[0], "a file shorter than the segment is passed over", ADOPT_NSPACE "-short",
          shortfile);

    if (!have_segment) {
        fprintf(stdout, "  SKIP: segment cases (%s)\n", why);
    } else {
        /* the control: without it, the cases below cannot tell a segment
         * passed over from one that simply failed to map */
        chmod(segment, 0600);
        check_segment(argv[0], "a segment only its owner can write is adopted",
                      ADOPT_NSPACE "-owner", segment, segaddr, segsize, true);
        chmod(segment, 0620);
        check_segment(argv[0], "a group-writable segment is passed over",
                      ADOPT_NSPACE "-grpw", segment, segaddr, segsize, false);
        chmod(segment, 0602);
        check_segment(argv[0], "a world-writable segment is passed over",
                      ADOPT_NSPACE "-othw", segment, segaddr, segsize, false);
        chmod(segment, 0600);
        if (0 != link(segment, seglink)) {
            report("a segment with a second link is passed over", 0,
                   "could not link the segment");
        } else {
            check_segment(argv[0], "a segment with a second link is passed over",
                          ADOPT_NSPACE "-nlink", seglink, segaddr, segsize, false);
            unlink(seglink);
        }
    }

    PMIx_server_finalize();

    unlink(slink);
    unlink(fifo);
    unlink(shortfile);
    unlink(segment);
    rmdir(dir);

    fprintf(stdout, "\n%d passed, %d failed\n", npass, nfail);
    return (0 == nfail) ? 0 : 1;
}
