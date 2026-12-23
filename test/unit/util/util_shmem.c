/*
 * Copyright (c) 2026      Nanook Consulting  All rights reserved.
 * $COPYRIGHT$
 *
 * Additional copyrights may follow
 *
 * $HEADER$
 *
 * Unit tests for src/util/pmix_shmem.c.
 *
 * A segment is a memfd: it has no name anyone can open. Its creator holds
 * a writable descriptor and maps it writable, writes what it holds, then
 * seals it - its own mapping becomes read-only and no one, the creator
 * included, can write the segment, map it writable or resize it again.
 * Readers are handed a read-only descriptor and map it read-only.
 *
 * Where a sealable memfd cannot be made (macOS, or an old kernel), there
 * are no segments at all and the test is skipped.
 *
 * Exit 0 if all tests pass, 77 if skipped, 1 otherwise.
 */

#include "src/include/pmix_config.h"
#include "src/include/pmix_globals.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef HAVE_UNISTD_H
#    include <unistd.h>
#endif
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#ifdef HAVE_SYS_STAT_H
#    include <sys/stat.h>
#endif

#include "pmix_common.h"
#include "src/util/pmix_fd.h"
#include "src/util/pmix_shmem.h"
#include "src/util/pmix_vmem.h"

#if PMIX_HAVE_MEMFD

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

/* How many descriptors this process has open */
static int nopen(void)
{
    struct rlimit rl;
    int n = 0;
    rlim_t max = 1024;

    if (0 == getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < max) {
        max = rl.rlim_cur;
    }
    for (int fd = 0; fd < (int) max; fd++) {
        if (0 <= fcntl(fd, F_GETFD)) {
            n++;
        }
    }
    return n;
}

static sigjmp_buf fault_env;

static void on_fault(int sig)
{
    (void) sig;
    siglongjmp(fault_env, 1);
}

/* Whether a store of c at p faults */
static int write_faults(volatile char *p, char c)
{
    struct sigaction sa, osegv, obus;
    volatile int faulted = 0;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_fault;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &osegv);
    sigaction(SIGBUS, &sa, &obus);
    if (0 == sigsetjmp(fault_env, 1)) {
        *p = c;
    } else {
        faulted = 1;
    }
    sigaction(SIGSEGV, &osegv, NULL);
    sigaction(SIGBUS, &obus, NULL);
    return faulted;
}

/* A created, attached, written and sealed segment, holding 'x' at the
 * start of its data. NULL if any step failed */
static pmix_shmem_t *sealed_segment(const char *name)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);

    if (NULL == shmem) {
        return NULL;
    }
    if (PMIX_SUCCESS != pmix_shmem_segment_create(shmem, 4096, name, 1) ||
        PMIX_SUCCESS != pmix_shmem_segment_attach(shmem, (uintptr_t) NULL, 0, 1)) {
        PMIX_RELEASE(shmem);
        return NULL;
    }
    ((volatile char *) shmem->data_address)[0] = 'x';
    if (PMIX_SUCCESS != pmix_shmem_segment_seal(shmem)) {
        PMIX_RELEASE(shmem);
        return NULL;
    }
    return shmem;
}

/* A reader's handle on what creator hands out */
static pmix_shmem_t *reader_of(const pmix_shmem_t *creator)
{
    pmix_shmem_t *reader = PMIX_NEW(pmix_shmem_t);

    if (NULL != reader) {
        reader->size = creator->size;
        reader->fd = dup(pmix_shmem_segment_reader_fd(creator));
    }
    return reader;
}

/* The segment is a memfd, and a new one reads as zero */
static void test_create(void)
{
    pmix_shmem_t *shmem;
    char link[PMIX_PATH_MAX], proc[64];
    volatile char *p;
    ssize_t n;
    int rc, before, zero = 1;

    before = nopen();
    shmem = PMIX_NEW(pmix_shmem_t);
    if (NULL == shmem) {
        report("create: fixture", 0);
        return;
    }
    rc = pmix_shmem_segment_create(shmem, 4096, "/no/such/dir/pmix-test.create", 1);
    report("create: a segment is made, whatever directory its name names", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(shmem);
        return;
    }
    report("create: the handle holds both descriptors", 0 <= shmem->fd && 0 <= shmem->wfd);
    report("create: the one to hand out is read-only",
           O_RDONLY == (fcntl(shmem->fd, F_GETFL) & O_ACCMODE));
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", shmem->fd);
    n = readlink(proc, link, sizeof(link) - 1);
    link[(0 < n) ? n : 0] = '\0';
    report("create: it is a memfd named for the segment",
           0 == strncmp(link, "/memfd:pmix-test.create", strlen("/memfd:pmix-test.create")));
    report("create: nothing is handed out before it is sealed",
           NULL == pmix_shmem_segment_reader(shmem) &&
           -1 == pmix_shmem_segment_reader_fd(shmem));

    rc = pmix_shmem_segment_attach(shmem, (uintptr_t) NULL, 0, 1);
    report("create: the creator attaches", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        p = (volatile char *) shmem->data_address;
        for (size_t i = 0; i < 4096; i++) {
            if (0 != p[i]) {
                zero = 0;
            }
        }
        report("create: a new segment reads as zero", zero);
        p[0] = 'x';
        report("create: the creator writes it", 'x' == p[0]);
        report("create: and keeps both descriptors until it seals",
               0 <= shmem->fd && 0 <= shmem->wfd);
    }
    PMIX_RELEASE(shmem);
    report("create: releasing the handle closes its descriptors", before == nopen());
}

/* Sealing makes the creator's own mapping read-only, and leaves only the
 * read-only descriptor */
static void test_seal(void)
{
    pmix_shmem_t *shmem = sealed_segment("pmix-test.seal");

    report("seal: a written segment seals", NULL != shmem);
    if (NULL == shmem) {
        return;
    }
    report("seal: the writable descriptor is closed", -1 == shmem->wfd && shmem->sealed);
    report("seal: the read-only one is now held to be handed out",
           -1 == shmem->fd && NULL != pmix_shmem_segment_reader(shmem) &&
           0 <= pmix_shmem_segment_reader_fd(shmem) &&
           O_RDONLY == (fcntl(pmix_shmem_segment_reader_fd(shmem), F_GETFL) & O_ACCMODE));
    report("seal: the creator still reads what it wrote",
           'x' == ((volatile char *) shmem->data_address)[0]);
    report("seal: its own mapping cannot be made writable again",
           0 != mprotect(shmem->data_address, 4096, PROT_READ | PROT_WRITE));
    report("seal: a write through it faults",
           write_faults((volatile char *) shmem->data_address + 1, 'y'));
    report("seal: a second seal is refused", PMIX_SUCCESS != pmix_shmem_segment_seal(shmem));
    PMIX_RELEASE(shmem);
}

/* Trimming a segment gives back what lies past the data it keeps: the
 * file is shorter, the handle says so, what was written stays, and a
 * reader told the new size maps it. "reserved" is whether the segment is
 * mapped over a reservation, whose address space must stay held. */
static void trim_case(const char *what, int reserved)
{
    const size_t page = (size_t) sysconf(_SC_PAGESIZE), big = 64 * page;
    const size_t full = pmix_shmem_utils_segment_footprint(big);
    const size_t cut = pmix_shmem_utils_segment_footprint(page + 1);
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t), *reader;
    uintptr_t base = 0;
    char name[128];
    struct stat st;
    void *got;
    int rc;

    if (NULL == shmem) {
        report("trim: fixture", 0);
        return;
    }
    if (reserved && PMIX_SUCCESS != pmix_vmem_reserve(VMEM_HOLE_BIGGEST, 0, full, &base)) {
        report("trim: a reservation", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    rc = pmix_shmem_segment_create(shmem, big, "pmix-test.trim", 1);
    if (PMIX_SUCCESS == rc) {
        rc = pmix_shmem_segment_attach(shmem, base,
                                       reserved ? PMIX_SHMEM_MAP_OVER_RESERVATION : 0, 1);
    }
    snprintf(name, sizeof(name), "trim, %s: fixture", what);
    report(name, PMIX_SUCCESS == rc && full == shmem->size);
    if (PMIX_SUCCESS != rc) {
        PMIX_RELEASE(shmem);
        return;
    }
    memset(shmem->data_address, 'x', page + 1);

    rc = pmix_shmem_segment_trim(shmem, 2 * big);
    snprintf(name, sizeof(name), "trim, %s: to more than it has changes nothing", what);
    report(name, PMIX_SUCCESS == rc && full == shmem->size);
    rc = pmix_shmem_segment_trim(shmem, page + 1);
    snprintf(name, sizeof(name), "trim, %s: the handle has the new size", what);
    report(name, PMIX_SUCCESS == rc && cut == shmem->size);
    snprintf(name, sizeof(name), "trim, %s: and so does the file", what);
    report(name, 0 == fstat(shmem->wfd, &st) && cut == (size_t) st.st_size);

    /* a hint, not MAP_FIXED: it lands there only if nothing is there */
    got = mmap((void *) ((uintptr_t) shmem->hdr_address + cut), page, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    snprintf(name, sizeof(name), "trim, %s: the address space past it is %s", what,
             reserved ? "still held" : "free");
    report(name, MAP_FAILED != got &&
           (reserved ? 1 : 0) == (got != (void *) ((uintptr_t) shmem->hdr_address + cut)));
    if (MAP_FAILED != got) {
        munmap(got, page);
    }

    rc = pmix_shmem_segment_seal(shmem);
    snprintf(name, sizeof(name), "trim, %s: it seals", what);
    report(name, PMIX_SUCCESS == rc);
    snprintf(name, sizeof(name), "trim, %s: a sealed one is refused", what);
    report(name, PMIX_SUCCESS != pmix_shmem_segment_trim(shmem, 1));
    reader = (PMIX_SUCCESS == rc) ? reader_of(shmem) : NULL;
    if (NULL != reader) {
        rc = pmix_shmem_segment_attach(reader, (uintptr_t) NULL, 0, 1);
        snprintf(name, sizeof(name), "trim, %s: a reader maps it and reads what was written", what);
        report(name, PMIX_SUCCESS == rc && 'x' == ((volatile char *) reader->data_address)[0] &&
               'x' == ((volatile char *) reader->data_address)[page]);
        PMIX_RELEASE(reader);
    }
    PMIX_RELEASE(shmem);
    if (reserved) {
        pmix_vmem_release(base, full);
    }
}

static void test_trim(void)
{
    trim_case("on its own", 0);
    trim_case("over a reservation", 1);
}

/* The read-only descriptor lasts as long as anything holds a reference
 * on it - a message waiting to be sent, say - and no longer */
static void test_reader_outlives_its_handle(void)
{
    pmix_shmem_t *shmem;
    pmix_fd_holder_t *reader;
    int before, fd;

    before = nopen();
    shmem = sealed_segment("pmix-test.outlive");
    if (NULL == shmem) {
        report("outlive: fixture", 0);
        return;
    }
    reader = pmix_shmem_segment_reader(shmem);
    PMIX_RETAIN(reader);
    fd = reader->fd;
    PMIX_RELEASE(shmem);
    report("outlive: a reference keeps the descriptor once the handle is gone",
           0 <= fcntl(fd, F_GETFD) && before + 1 == nopen());
    PMIX_RELEASE(reader);
    report("outlive: and it closes with the last reference", before == nopen());
}

/* Through any descriptor at all - one opened for writing included - a
 * sealed segment cannot be written, mapped writable, resized or unsealed */
static void test_sealed_against_everyone(void)
{
    pmix_shmem_t *shmem = sealed_segment("pmix-test.everyone");
    char proc[64], c = 'z';
    void *addr;
    int fd, seals;

    if (NULL == shmem) {
        report("everyone: fixture", 0);
        return;
    }
    /* A memfd's owner can change its mode and reopen it for writing, so
     * that is what this process does: the seal is what has to hold. */
    (void) fchmod(pmix_shmem_segment_reader_fd(shmem), 0600);
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", pmix_shmem_segment_reader_fd(shmem));
    fd = open(proc, O_RDWR);
    report("everyone: its owner can reopen it for writing", 0 <= fd);
    if (0 <= fd) {
        addr = mmap(NULL, shmem->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        report("everyone: ...and still cannot map it writable", MAP_FAILED == addr);
        if (MAP_FAILED != addr) {
            munmap(addr, shmem->size);
        }
        report("everyone: ...or write it", 0 > pwrite(fd, &c, 1, 4096));
        seals = fcntl(fd, F_GET_SEALS);
        report("everyone: ...or change its seals",
               0 <= seals && (F_SEAL_SEAL & seals) && (F_SEAL_WRITE & seals));
        report("everyone: and it is unchanged",
               'x' == ((volatile char *) shmem->data_address)[0]);
        /* last: were the resize let through, the mapping would no longer
         * be backed, and reading it would fault */
        report("everyone: ...or resize it", 0 != ftruncate(fd, 0));
        close(fd);
    }
    PMIX_RELEASE(shmem);
}

/* A reader maps the segment from the read-only descriptor it was handed,
 * and closes it once mapped */
static void test_reader(void)
{
    pmix_shmem_t *creator = sealed_segment("pmix-test.reader"), *reader;
    int rc;

    if (NULL == creator) {
        report("reader: fixture", 0);
        return;
    }
    reader = reader_of(creator);
    rc = pmix_shmem_segment_attach(reader, (uintptr_t) NULL, 0, 1);
    report("reader: attaches from the descriptor it was handed", PMIX_SUCCESS == rc);
    if (PMIX_SUCCESS == rc) {
        report("reader: and closes it once mapped", -1 == reader->fd);
        report("reader: sees what the creator wrote",
               'x' == ((volatile char *) reader->data_address)[0]);
        report("reader: its mapping cannot be made writable",
               0 != mprotect(reader->hdr_address, reader->size, PROT_READ | PROT_WRITE));
        report("reader: a write through it faults",
               write_faults((volatile char *) reader->data_address + 1, 'y'));
        report("reader: and changes nothing",
               'y' != ((volatile char *) creator->data_address)[1]);
        report("reader: cannot seal", PMIX_SUCCESS != pmix_shmem_segment_seal(reader));
    }
    PMIX_RELEASE(reader);
    PMIX_RELEASE(creator);
}

/* A child forked while the creator builds the segment does not inherit
 * its writable mapping, which would keep the seal from being added */
static void test_fork_does_not_block_the_seal(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    int status;
    pid_t child;

    if (PMIX_SUCCESS != pmix_shmem_segment_create(shmem, 4096, "pmix-test.fork", 1) ||
        PMIX_SUCCESS != pmix_shmem_segment_attach(shmem, (uintptr_t) NULL, 0, 1)) {
        report("fork: fixture", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    child = fork();
    if (0 == child) {
        sleep(5);
        _exit(0);
    }
    report("fork: the segment seals while a child forked during its build lives",
           PMIX_SUCCESS == pmix_shmem_segment_seal(shmem));
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    PMIX_RELEASE(shmem);
}

/* A child forked after the segment is mapped and before the mapping is
 * marked not to be inherited does hold a writable mapping of it, until it
 * execs or exits. The seal waits for that rather than failing. The
 * child is given such a mapping here through one that is never marked. */
static void test_seal_waits_for_a_child(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    void *other;
    pid_t child;
    int status;

    if (PMIX_SUCCESS != pmix_shmem_segment_create(shmem, 4096, "pmix-test.wait", 1) ||
        PMIX_SUCCESS != pmix_shmem_segment_attach(shmem, (uintptr_t) NULL, 0, 1)) {
        report("seal wait: fixture", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    other = mmap(NULL, shmem->size, PROT_NONE, MAP_SHARED, shmem->wfd, 0);
    if (MAP_FAILED == other) {
        report("seal wait: fixture", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    child = fork();
    if (0 == child) {
        usleep(200000);
        _exit(0);
    }
    munmap(other, shmem->size);
    if (0 > child) {
        report("seal wait: fixture", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    report("seal wait: sealed once a child holding a writable mapping has gone",
           PMIX_SUCCESS == pmix_shmem_segment_seal(shmem) && shmem->sealed);
    waitpid(child, &status, 0);
    PMIX_RELEASE(shmem);
}

/* A seal that cannot be added leaves the handle as it was: unsealed, and
 * its creator's to write. Another writable mapping of the segment is
 * what keeps the kernel from adding it */
static void test_failed_seal_leaves_it_writable(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    void *other;

    if (PMIX_SUCCESS != pmix_shmem_segment_create(shmem, 4096, "pmix-test.noseal", 1) ||
        PMIX_SUCCESS != pmix_shmem_segment_attach(shmem, (uintptr_t) NULL, 0, 1)) {
        report("failed seal: fixture", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    other = mmap(NULL, shmem->size, PROT_READ | PROT_WRITE, MAP_SHARED, shmem->wfd, 0);
    if (MAP_FAILED == other) {
        report("failed seal: fixture", 0);
        PMIX_RELEASE(shmem);
        return;
    }
    report("failed seal: refused while another writable mapping exists",
           PMIX_SUCCESS != pmix_shmem_segment_seal(shmem));
    report("failed seal: the handle is still unsealed, with nothing to hand out",
           !shmem->sealed && 0 <= shmem->wfd && NULL == pmix_shmem_segment_reader(shmem));
    report("failed seal: and its creator still writes it",
           shmem->attached && !write_faults((volatile char *) shmem->data_address, 'w') &&
           'w' == ((volatile char *) shmem->data_address)[0]);
    munmap(other, shmem->size);
    report("failed seal: once the other mapping is gone, it seals",
           PMIX_SUCCESS == pmix_shmem_segment_seal(shmem));
    PMIX_RELEASE(shmem);
}

/* A reader maps only a sealed segment */
static void test_reader_refuses_unsealed(void)
{
    pmix_shmem_t *creator = PMIX_NEW(pmix_shmem_t), *reader = NULL;

    if (PMIX_SUCCESS != pmix_shmem_segment_create(creator, 4096, "pmix-test.unsealed", 1) ||
        PMIX_SUCCESS != pmix_shmem_segment_attach(creator, (uintptr_t) NULL, 0, 1)) {
        report("unsealed: fixture", 0);
        PMIX_RELEASE(creator);
        return;
    }
    reader = PMIX_NEW(pmix_shmem_t);
    reader->size = creator->size;
    reader->fd = dup(creator->fd);
    report("unsealed: a reader declines a segment that is not sealed",
           PMIX_ERR_NOT_SUPPORTED == pmix_shmem_segment_attach(reader, (uintptr_t) NULL, 0, 1) &&
           !reader->attached);
    report("unsealed: and keeps the descriptor it was given", 0 <= reader->fd);
    PMIX_RELEASE(reader);
    PMIX_RELEASE(creator);
}

/* A segment is not executable, and cannot be made so */
static void test_not_executable(void)
{
#if defined(MFD_NOEXEC_SEAL) && defined(F_SEAL_EXEC)
    pmix_shmem_t *shmem = sealed_segment("pmix-test.noexec");
    struct stat sb;
    int seals;

    if (NULL == shmem) {
        report("noexec: fixture", 0);
        return;
    }
    seals = fcntl(pmix_shmem_segment_reader_fd(shmem), F_GET_SEALS);
    if (0 <= seals && (F_SEAL_EXEC & seals)) {
        report("noexec: the memfd has no execute permission, sealed so",
               0 == fstat(pmix_shmem_segment_reader_fd(shmem), &sb) && 0 == (sb.st_mode & 0111));
    } else {
        fprintf(stdout, "  SKIP: this kernel does not seal a memfd against exec\n");
    }
    PMIX_RELEASE(shmem);
#else
    fprintf(stdout, "  SKIP: no MFD_NOEXEC_SEAL here\n");
#endif
}

/* A reader that was handed nothing has nothing to map */
static void test_reader_needs_a_descriptor(void)
{
    pmix_shmem_t *reader = PMIX_NEW(pmix_shmem_t);
    pmix_status_t rc;

    if (NULL == reader) {
        report("no descriptor: fixture", 0);
        return;
    }
    reader->size = 2 * (size_t) sysconf(_SC_PAGESIZE);
    rc = pmix_shmem_segment_attach(reader, (uintptr_t) NULL, 0, 1);
    report("no descriptor: refused", PMIX_ERR_FILE_OPEN_FAILURE == rc);
    report("no descriptor: nothing mapped", !reader->attached && NULL == reader->hdr_address);
    PMIX_RELEASE(reader);
}

/* An attach that fails keeps the descriptor, so the caller can try again
 * somewhere else - the server's search for a free address does exactly
 * that, with the creator's writable descriptor */
static void test_failed_attach_keeps_the_descriptor(void)
{
    pmix_shmem_t *creator = PMIX_NEW(pmix_shmem_t), *reader;
    size_t page = (size_t) sysconf(_SC_PAGESIZE);
    pmix_status_t rc;
    void *taken;

    /* an address that cannot be honored: one with a mapping of ours at it.
     * (A low one is refused only to a process without CAP_SYS_RAWIO) */
    taken = mmap(NULL, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED == taken || NULL == creator ||
        PMIX_SUCCESS != pmix_shmem_segment_create(creator, 4096, "pmix-test.retry", 1)) {
        report("retry: fixture", 0);
        if (MAP_FAILED != taken) {
            munmap(taken, page);
        }
        if (NULL != creator) {
            PMIX_RELEASE(creator);
        }
        return;
    }
    rc = pmix_shmem_segment_attach(creator, (uintptr_t) taken, PMIX_SHMEM_MUST_MAP_AT_RADDR, 1);
    report("retry: creator's attach at a taken address fails", PMIX_SUCCESS != rc);
    report("retry: creator keeps its writable descriptor", 0 <= creator->wfd);
    rc = pmix_shmem_segment_attach(creator, (uintptr_t) NULL, 0, 1);
    report("retry: creator attaches on the second try", PMIX_SUCCESS == rc);
    report("retry: and seals", PMIX_SUCCESS == pmix_shmem_segment_seal(creator));

    reader = reader_of(creator);
    rc = pmix_shmem_segment_attach(reader, (uintptr_t) taken, PMIX_SHMEM_MUST_MAP_AT_RADDR, 1);
    report("retry: reader's attach at a taken address fails", PMIX_SUCCESS != rc);
    report("retry: reader keeps its descriptor", 0 <= reader->fd);
    rc = pmix_shmem_segment_attach(reader, (uintptr_t) NULL, 0, 1);
    report("retry: reader attaches on the second try", PMIX_SUCCESS == rc);

    PMIX_RELEASE(reader);
    PMIX_RELEASE(creator);
    munmap(taken, page);
}

/* A create that fails holds nothing afterwards. Provoke the failure with
 * a size no memfd will be given */
static void test_failed_create_holds_nothing(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    int rc, before;

    if (NULL == shmem) {
        report("failed-create: fixture", 0);
        return;
    }
    before = nopen();
    rc = pmix_shmem_segment_create(shmem, (size_t) 1 << 62, "pmix-test.toobig", 1);
    if (PMIX_SUCCESS == rc) {
        report("failed-create: could not provoke a failure (skipped)", 1);
    } else {
        report("failed-create: no descriptor left open",
               before == nopen() && -1 == shmem->fd && -1 == shmem->wfd);
    }
    PMIX_RELEASE(shmem);
}

/* One handle maps one segment: an attach or a create on a handle that is
 * attached is refused, and the segment it holds survives. The attach's
 * own failure path detaches, so absorbing the call would let a second
 * attach that merely failed to find an address unmap the segment the
 * caller was holding */
static void test_attached_handle_is_refused(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    int rc;

    if (NULL == shmem ||
        PMIX_SUCCESS != pmix_shmem_segment_create(shmem, 4096, "pmix-test.reattach", 1) ||
        PMIX_SUCCESS != pmix_shmem_segment_attach(shmem, (uintptr_t) NULL, 0, 1)) {
        report("reattach: fixture", 0);
        if (NULL != shmem) {
            PMIX_RELEASE(shmem);
        }
        return;
    }
    rc = pmix_shmem_segment_attach(shmem, (uintptr_t) 0x1000, PMIX_SHMEM_MUST_MAP_AT_RADDR, 1);
    report("reattach: refused", PMIX_SUCCESS != rc);
    report("reattach: the held segment survives", shmem->attached && NULL != shmem->hdr_address);
    rc = pmix_shmem_segment_create(shmem, 4096, "pmix-test.reattach", 1);
    report("reattach: a create on it is refused", PMIX_ERR_BAD_PARAM == rc);
    report("reattach: and leaves the segment alone",
           shmem->attached && NULL != shmem->hdr_address && 0 <= shmem->fd);
    PMIX_RELEASE(shmem);
}

/* A handle whose create or attach failed is reused for the next try - a
 * gds/shmem3 slot keeps its handle across a failure - and the create
 * lets go of what the handle still held rather than leaking it */
static void test_create_reuses_an_unattached_handle(void)
{
    pmix_shmem_t *shmem = PMIX_NEW(pmix_shmem_t);
    int rc, before;

    if (NULL == shmem) {
        report("reuse: fixture", 0);
        return;
    }
    before = nopen();
    rc = pmix_shmem_segment_create(shmem, 4096, "pmix-test.reuse", 1);
    report("reuse: first create", PMIX_SUCCESS == rc);
    rc = pmix_shmem_segment_create(shmem, 4096, "pmix-test.reuse", 1);
    report("reuse: a second create on the unattached handle", PMIX_SUCCESS == rc);
    report("reuse: holds two descriptors, not four", before + 2 == nopen());
    PMIX_RELEASE(shmem);
}

#endif /* PMIX_HAVE_MEMFD */

int main(int argc, char **argv)
{
    PMIX_HIDE_UNUSED_PARAMS(argc, argv);

    fprintf(stdout, "\n=== pmix_shmem unit tests ===\n\n");

#if PMIX_HAVE_MEMFD
    if (PMIX_SUCCESS != pmix_shmem_probe()) {
        fprintf(stdout, "  SKIP: no sealable memfd here, so no segments\n");
        return 77;
    }
    test_create();
    test_seal();
    test_trim();
    test_reader_outlives_its_handle();
    test_sealed_against_everyone();
    test_reader();
    test_reader_needs_a_descriptor();
    test_fork_does_not_block_the_seal();
    test_seal_waits_for_a_child();
    test_failed_seal_leaves_it_writable();
    test_reader_refuses_unsealed();
    test_not_executable();
    test_failed_attach_keeps_the_descriptor();
    test_failed_create_holds_nothing();
    test_attached_handle_is_refused();
    test_create_reuses_an_unattached_handle();

    fprintf(stdout, "\nResults: %d passed, %d failed\n\n", npass, nfail);
    return (nfail > 0) ? 1 : 0;
#else
    fprintf(stdout, "  SKIP: no memfd here, so no segments\n");
    return 77;
#endif
}
